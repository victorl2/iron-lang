/* typecheck.c — Type checking pass for Iron.
 *
 * Walks the name-resolved AST and:
 *   1. Annotates every expression node with resolved_type.
 *   2. Annotates val/var decls with declared_type.
 *   3. Annotates func/method decls with resolved_return_type.
 *   4. Checks: type assignments, return types, val immutability, nullable
 *      access, flow-sensitive narrowing, interface completeness,
 *      ConstructExpr disambiguation.
 *
 * Scope strategy:
 *   The type checker mirrors the resolver's scope structure, pushing/popping
 *   scopes as it enters functions and blocks, and defining symbols as it
 *   encounters val/var/param declarations.
 *
 *   For IDENT lookup, the type checker first checks the narrowing map, then
 *   looks up in the type-checker scope chain.  This guarantees param types
 *   (set at function entry) are visible to the body.
 *
 *   For ASSIGN mutability: uses resolved_sym->is_mutable directly (set by
 *   the resolver) since that's the authoritative source of mutability.
 *
 * No implicit numeric conversions — Int and Float are distinct types.
 * Narrowing map: stb_ds hash map from symbol name to narrowed type.
 */

#include "analyzer/stdlib_private.h"
#include "analyzer/typecheck.h"
#include "analyzer/thread_safety.h"
#include "analyzer/list_ownership.h"
#include "analyzer/method_index.h"
#include "hir/stdlib_origin.h"
#include "analyzer/generics.h"
#include "analyzer/list_ownership.h"
#include "analyzer/resolve.h"
#include "lexer/lexer.h"
#include "util/strbuf.h"
#include "parser/printer.h"
#include "analyzer/typo_candidate.h"
#include "analyzer/ml_prune.h"
#include "analyzer/intrinsics.h"
#include "analyzer/view_check.h"
#include "comptime/comptime.h"
#include "vendor/stb_ds.h"

#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>

/* Saturating snprintf-append into a fixed buffer. snprintf returns the
 * WOULD-BE length on truncation, so a naive `pos += snprintf(...)`
 * accumulation lets pos exceed the buffer; the next append then computes an
 * out-of-bounds base pointer and an underflowed (huge) size_t remaining
 * size. This helper clamps pos to bufsz-1 before and after each append so
 * truncation degrades to a shortened message instead of a buffer overflow. */

/* A `for x in xs` loop variable is a copy of the element, so mutating it is
 * rejected; point the user at indexing instead. */
/* A tuple returns several values and is taken apart at once (manual 2.4);
 * a list of them compiled into C that used an undeclared list type. */
#define TUPLE_LIST_MSG  "a list cannot hold tuples"
#define TUPLE_LIST_HELP "tuples return several values and are taken apart at once; " \
                        "for a list of records, declare an object with named fields"

/* Where Void is allowed (manual 2.1.1, #1428, #1533): as a result type, as
 * the pointee of `*unchecked Void`, as a type argument of an enum. Every
 * other position is E0388 with this message; the help says what the
 * position was. */
#define VOID_MSG        "Void is not allowed here"
#define VOID_HELP_TYPE  "Void is the result type of a function that returns nothing " \
                        "(`-> Void`), the pointee of `*unchecked Void`, or a type " \
                        "argument of an enum (`Result[Void, E]`); it has no value " \
                        "to hold, pass or store"
#define VOID_HELP_PTR   "a pointer to Void is opaque: write `*unchecked Void`"
#define VOID_HELP_VALUE "this call returns nothing, so it has no value to use; " \
                        "call it as a statement of its own"
#define VOID_HELP_TRY   "the Ok of this Result carries nothing, so `try` has no value " \
                        "to use here; write it as a statement of its own"
#define VOID_HELP_INFER "the type inferred here has Void where a value is held; " \
                        "Void is only a result type, the pointee of `*unchecked Void` " \
                        "or a type argument of an enum"
#define VOID_HELP_ENUM  "a type parameter of an enum can be Void only when it is " \
                        "the whole payload of every variant that uses it, as in `Ok(T)`"
#define VOID_HELP_GENERIC "a type parameter of a generic function or object cannot be " \
                        "Void: its instance would hold or pass a value of it"
#define VOID_HELP_BIND  "a variant whose payload is Void carries nothing: " \
                        "write `_` in its place"

#define LOOP_VAR_MUT_HELP \
    "the loop variable is a copy of the element; index the collection " \
    "to mutate it in place: 'for i in range(len(xs)) { xs[i].m() }'"
static bool sym_is_loop_var(const Iron_Symbol *sym) {
    return sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_FOR;
}

static int iron_sat_appendf(char *buf, int pos, size_t bufsz,
                            const char *fmt, ...) {
    if (pos < 0) pos = 0;
    if ((size_t)pos > bufsz - 1) pos = (int)(bufsz - 1);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + pos, bufsz - (size_t)pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        pos += n;
        if ((size_t)pos > bufsz - 1) pos = (int)(bufsz - 1);
    }
    return pos;
}

/* ── Type checker context ────────────────────────────────────────────────── */

/* A multiversion body includes a baseline implementation. It can select
 * target-dependent intrinsics, but cannot call a target-only function. */
enum { IRON_CPU_DISPATCH_CONTEXT = 1u << 8 };

typedef enum {
    RETURN_TO_FUNCTION,
    RETURN_TO_SPAWN,
    RETURN_FROM_ITERATION
} ReturnTarget;

typedef struct {
    char        *key;   /* stb_ds strdup key */
    Iron_Type   *value;
} NarrowEntry;

typedef struct {
    char        *key;   /* stb_ds strdup key -- mangled name */
    Iron_Type   *value; /* the in-progress or completed mono type */
} MonoRegistryEntry;

/* Phase 85 INIT: branch-local definite-assignment set entry. stb_ds
 * string-set where presence of a key means the named field is still
 * unassigned on the current control-flow path. value is a sentinel (always
 * 1 when present). Use sh_new_strdup(...) to allocate, shput/shget/shdel
 * to mutate, shlen to query size, shfree to release. */
typedef struct {
    const char  *key;
    int          value;
} InitUnassignedEntry;

typedef struct {
    Iron_Arena        *arena;
    Iron_DiagList     *diags;
    Iron_Scope        *global_scope;
    Iron_Scope        *program_scope;  /* all materialized instances */
    Iron_Scope        *current_scope;   /* type-checker's own scope chain */
    Iron_Type         *current_return_type;  /* expected return type; NULL outside funcs */
    const char        *current_method_type;  /* owning type name if in method */
    /* Phase 83-02 ACCESS-05: true when the currently-checked method is a
     * parser-synthesized accessor (getter or setter for a pub field). The
     * typechecker uses this to suppress its own is_pub_access/is_pub_setter
     * rewrites inside accessor bodies — the synth getter's `self.field` read
     * and synth setter's `self.field = _v` write are supposed to be direct
     * field accesses, otherwise HIR would infinitely re-dispatch through the
     * same accessor. */
    bool               in_synth_accessor;
    /* Type of the innermost enclosing `match` subject, so case patterns bind
     * payloads with the subject's instantiated payload types. */
    Iron_Type         *match_subject_type;
    /* Function type expected where the next lambda is checked (a call
     * argument or an annotated binding); consumed by the lambda arm. */
    Iron_Type         *lambda_expected_type;
    /* The type a call or construction is checked against (an annotation,
     * an assignment target, a parameter, a return or field type, a list
     * element): its omitted type arguments come from it (#626). Set by
     * check_expr_with_expected for that node only; take_expected reads it
     * once. */
    Iron_Node         *expected_node;
    Iron_Type         *expected_type;
    /* Phase 84 MUTTIER-02/03: tracks whether the enclosing method is readonly
     * or pure. Both bits saved/restored around every method body in
     * check_method_decl (mirrors in_synth_accessor pattern). `in_readonly_method`
     * is set when the method is readonly OR pure — pure implies readonly for
     * self-writes, so the self-write check branches on `in_readonly_method`
     * and picks the tier-specific error code based on `in_pure_method`. */
    bool               in_readonly_method;
    /* Checking an arm value of a value match as an assignment
     * (check_match_arm_value). */
    bool               in_match_arm_value;
    bool               in_pure_method;
    /* Phase 85 INIT-04/05/06/09/10/11/12/14: true when the enclosing method
     * is an is_init=true MethodDecl. Plan 85-02 reads this bit to drive the
     * definite-assignment analysis (unassigned_fields below) and to gate
     * the seven INIT error codes (E0246..E0252). Saved/restored around every
     * method body in check_method_decl (mirrors in_synth_accessor). */
    bool               in_init_method;
    /* The generic enum instance a construct is expected to produce (an
     * annotation, a return, an argument): its payload arguments are checked
     * against the instance's payload types, so `null`, `[]` and nested
     * open constructs take their types from it. Consumed (cleared) by the
     * construct it was set for. */
    Iron_Type         *enum_construct_expected;
    /* Phase 24 DROP-01/06 (Plan 24-02): true when the enclosing method is a
     * drop or copy block respectively. Saved/restored around every method body
     * in check_method_decl (mirrors in_init_method pattern). Used to gate
     * E0288 (drop early-return) and to enable copy-site context. */
    bool               in_drop_method;
    bool               in_copy_method;
    /* Phase 85 INIT-05: the Iron_Node* currently being checked as an
     * assignment's LHS. The IRON_NODE_ASSIGN handler sets this to `as->target`
     * around its check_expr call; the IRON_NODE_FIELD_ACCESS handler
     * compares pointer equality to suppress the E0246 read-before-assign
     * check on the write path (`self.x = ...` must not count as a read of
     * self.x). Set back to NULL after the target is checked. Only the
     * OUTERMOST field-access node in the chain matches this pointer — a
     * nested `self.inner` read inside `self.inner.field = v` still surfaces
     * E0246 if `inner` is unassigned. */
    Iron_Node         *cur_assign_target;
    /* Phase 85 INIT-04/05/06/12: branch-local definite-assignment set.
     * stb_ds string-set — presence of a field name => the field is still
     * unassigned on the current control-flow path. Populated at init body
     * entry with every field on the enclosing ObjectDecl; removed on
     * self.<field> writes; union-merged across then/else branches; saved
     * and restored around loop bodies (possibly-zero-iteration correctness).
     * Freed and the previous pointer restored at init body exit. */
    InitUnassignedEntry *unassigned_fields;
    NarrowEntry       *narrowed;             /* stb_ds map: sym name -> narrowed type */
    /* Bindings whose null-check narrowing an assignment ended (stb_ds
     * array, in order). A block, branch or loop restores the narrowing map
     * it started with, then ends again every narrowing killed since its
     * start: `if c { x = null }` leaves x un-narrowed after the if. */
    const char       **narrow_kills;
    Iron_Program      *program;              /* for method return type lookup */
    unsigned           target_features;
    ReturnTarget       return_target;
    /* Where a `try` would return to (#2037): the declared function or
     * method being checked (NULL in a global's initializer), whether the
     * innermost function is a lambda, and the return type of the function
     * around that lambda, a spawn body or a parallel for body. */
    const char        *try_fn_name;
    const Iron_Node   *try_chain_recv;       /* receiver of the chain a 'try' is applied to */
    bool               try_in_lambda;
    Iron_Type         *try_outer_return;
    MonoRegistryEntry *mono_registry;        /* stb_ds map: mangled_name -> mono Iron_Type* (cycle detection + caching) */
    /* Phase 87-02 SELF-01/02/03: name of the enclosing ObjectDecl when
     * checking a method body or resolving a method's return type. Set at
     * check_method_decl entry; restored at exit. NULL at top-level scope.
     * Consulted by resolve_type_annotation when ann->is_self_type is true
     * to substitute the concrete enclosing type instead of Self. */
    const char        *enclosing_type_name;
    /* Phase 28 ARENA-08 (Plan 28-03): lexical nesting depth of `in arena {}`
     * blocks (IRON_NODE_IN_ARENA). Incremented on body entry, decremented on
     * exit (mirrors the readonly/init save-restore bookkeeping). When > 0, an
     * `rc T(...)` (IRON_NODE_RC) or `weak rc null` (IRON_NODE_WEAK_RC_NULL)
     * allocation textually inside the block emits E0301 (IRON_ERR_RC_IN_ARENA)
     * — the closed-policy lattice {stack, heap, rc, weak rc, arena} forbids
     * refcounted policies inside an arena. */
    int                in_arena_block_depth;
    const _Atomic bool *cancel_flag;         /* HARD-05: NULL means never cancel */
    /* Loops enclosing the statement being checked, for break / continue;
     * 0 inside a lambda, defer or spawn body. */
    int                loop_depth;
    bool               loop_is_parallel;  /* the innermost loop is a parallel for */
    /* The next INT_LIT checked is the operand of a unary minus, where
     * 9223372036854775808 is the magnitude of the smallest Int. */
    bool               int_lit_negated;
    /* Checking an interface default body copied into an implementor: it
     * is that type's own method, so its private members are in reach. */
    bool               in_iface_default;
    /* The iterable of the for loop being checked: the one place a
     * `range(n)` call is allowed. */
    Iron_Node         *for_iterable;
    /* The operand of the heap expression being checked: `heap [UInt8; 100]`
     * allocates a sized buffer, the one place `[T; N]` is a value. */
    Iron_Node         *heap_operand;
    /* the callee of the call being checked: a built-in function may only
     * be named there */
    Iron_Node         *call_callee;
    /* Where "a list cannot hold tuples" was last reported: an annotated
     * binding has the tuple list in its type and in its literal (#322). */
    const char        *tuple_list_file;
    uint32_t           tuple_list_line;
    /* The expression that is a statement of its own: the one place a call
     * that returns nothing may stand (E0388 elsewhere). */
    const Iron_Node   *stmt_expr;
    /* The receiver of the method call being checked: Void there is E0220,
     * which names the method. */
    const Iron_Node   *void_receiver;
    /* Set by the caller for the next annotation resolved: it is the pointee
     * of `*unchecked`, a type argument of an enum or of `Ptr.cast`, where a
     * bare `Void` is allowed. Read and cleared on entry. */
    bool               void_arg_ok;
    /* Where a private interface of another file was last reported: an
     * annotation is resolved more than once (signature pre-pass, body). */
    const char        *private_iface_file;
    uint32_t           private_iface_line;
    uint32_t           private_iface_col;
    /* defer bodies enclosing the statement, for return; 0 inside a lambda
     * or spawn body. */
    int                defer_depth;
    /* The collection bindings the enclosing `for` loops of this body iterate
     * (#734); emptied inside a lambda, which runs on its own. */
    struct { Iron_Symbol *symbol; bool is_map; } iterables[16];
    int                iterable_count;
    /* The program's methods by type and name (tc_methods), so a call's
     * lookup is not a scan of every declaration (#1165). */
    Iron_MethodIndex  *methods;
    /* Its objects by name (tc_objects), for iron_generics_is_template. */
    Iron_ObjectIndex  *objects;
    /* The file of the function or method whose body is being checked. The
     * nodes of a reflection loop's expansion carry the span of the field
     * they were expanded for, which may be in another file: what the
     * standard library keeps private is decided by where the code is. */
    const char        *body_file;
    Iron_Span          body_span;
    /* How many objects (patches aside), enums and interfaces of the program
     * have each name (type_name_declared_twice): counted once, then again
     * only for the declarations added since. Keys are the declarations' own
     * names, not copies. */
    struct { const char *key; int value; } *type_name_counts;
    int                type_names_counted;   /* decls[0..n) are counted */
} TypeCtx;

/* The method index of ctx->program, current with its declarations. */
static Iron_MethodIndex *tc_methods(TypeCtx *ctx) {
    if (!ctx->program) return NULL;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    else
        iron_method_index_sync(ctx->methods, ctx->program->decls, ctx->program->decl_count);
    return ctx->methods;
}

/* The object index of ctx->program, current with its declarations. */
static Iron_ObjectIndex *tc_objects(TypeCtx *ctx) {
    if (!ctx->program) return NULL;
    if (!ctx->objects)
        ctx->objects = iron_object_index_new(ctx->program->decls, ctx->program->decl_count);
    else
        iron_object_index_sync(ctx->objects, ctx->program->decls, ctx->program->decl_count);
    return ctx->objects;
}

static void emit_error(TypeCtx *ctx, int code, Iron_Span span,
                       const char *msg, const char *suggestion);
/* `for x in xs { ... }`: the body must not add to, remove from or replace
 * xs itself: the loop reads the elements in place, and the list would move
 * or lose them under it. What the compiler cannot see (a call, a closure)
 * is caught at run time by the loop's pin on the list. */
static bool iterated_collection_changed(TypeCtx *ctx, Iron_Node *place, Iron_Span span,
                                  const char *what) {
    if (!place || place->kind != IRON_NODE_IDENT || ctx->iterable_count == 0) return false;
    Iron_Symbol *sym = ((Iron_Ident *)place)->resolved_sym;
    if (!sym) return false;
    for (int i = 0; i < ctx->iterable_count; i++) {
        if (ctx->iterables[i].symbol != sym) continue;
        char msg[256];
        const char *kind = ctx->iterables[i].is_map ? "map" : "list";
        snprintf(msg, sizeof(msg), "cannot %s %s '%s' inside a for loop over it",
                 what, kind, ((Iron_Ident *)place)->name ? ((Iron_Ident *)place)->name : "?");
        emit_error(ctx, IRON_ERR_LIST_CHANGED_IN_LOOP, span, msg,
                   "collect the changes and apply them after the loop, or loop over"
                   " `xs.copy()` or over indices with `while`");
        return true;
    }
    return false;
}

static void emit_error(TypeCtx *ctx, int code, Iron_Span span,
                       const char *msg, const char *suggestion);
/* A tuple, or an optional one: neither is a list element (#1312, #1479). */
static bool type_is_tuple_elem(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_TUPLE;
}

static void report_tuple_list(TypeCtx *ctx, Iron_Span sp) {
    if (ctx->tuple_list_file && sp.filename && sp.line == ctx->tuple_list_line &&
        strcmp(ctx->tuple_list_file, sp.filename) == 0)
        return;
    ctx->tuple_list_file = sp.filename;
    ctx->tuple_list_line = sp.line;
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, sp, TUPLE_LIST_MSG, TUPLE_LIST_HELP);
}

/* Does `t` have Void where a value is held, at any depth? Not the type
 * Void itself (a result), not the result of a function type, the pointee
 * of an unchecked pointer or a type argument of an enum. */
static bool has_void_position(const Iron_Type *t, int depth) {
    if (!t || depth > 24) return false;
#define VOID_AT(x) ((x) && ((x)->kind == IRON_TYPE_VOID || has_void_position((x), depth + 1)))
    switch ((int)t->kind) {
        case IRON_TYPE_ARRAY:    return VOID_AT(t->array.elem);
        case IRON_TYPE_NULLABLE: return VOID_AT(t->nullable.inner);
        case IRON_TYPE_RC:       return VOID_AT(t->rc.inner);
        case IRON_TYPE_WEAK_RC:  return VOID_AT(t->weak_rc.inner);
        case IRON_TYPE_VIEW:     return VOID_AT(t->view.elem);
        case IRON_TYPE_SIMD:     return VOID_AT(t->simd.elem);
        case IRON_TYPE_PTR:
            if (t->ptr.pointee && t->ptr.pointee->kind == IRON_TYPE_VOID)
                return !t->ptr.is_unchecked;
            return has_void_position(t->ptr.pointee, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (VOID_AT(t->tuple.elem_types[i])) return true;
            return false;
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                if (VOID_AT(t->func.param_types[i])) return true;
            return has_void_position(t->func.return_type, depth + 1);
        case IRON_TYPE_OBJECT:
            return VOID_AT(t->object.elem) || VOID_AT(t->object.elem2);
        case IRON_TYPE_ENUM:
            for (int i = 0; t->enu.type_args && i < t->enu.type_arg_count; i++)
                if (has_void_position(t->enu.type_args[i], depth + 1)) return true;
            return false;
        default:
            return false;
    }
#undef VOID_AT
}

/* Void outside the positions it is allowed in (E0388). Once per source
 * line: an annotation is resolved more than once (signature pre-pass,
 * body, each round of generic instances), and the same Void is met in the
 * annotation and again in the value written for it. */
static void report_void(TypeCtx *ctx, Iron_Span sp, const char *help) {
    for (int i = ctx->diags->count - 1; i >= 0; i--) {
        const Iron_Diagnostic *d = &ctx->diags->items[i];
        if (d->code == IRON_ERR_VOID_POSITION && d->span.line == sp.line &&
            d->span.filename && sp.filename &&
            strcmp(d->span.filename, sp.filename) == 0)
            return;
    }
    emit_error(ctx, IRON_ERR_VOID_POSITION, sp, VOID_MSG, help);
}

/* `guard.get()` hands out a copy of the locked value: not for a nocopy
 * one, which would then be dropped by the copy and by the lock. */
static void check_guard_get_nocopy(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                   const char *guard, Iron_Type *elem) {
    const Iron_Type *nc = iron_type_nocopy_part(elem);
    if (!nc) return;
    iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, false, nc, "get()",
                       strcmp(guard, "MutexGuard") == 0
                       ? "store a shared reference in the Mutex so get() returns a shared reference"
                       : "store a shared reference in the RWLock so get() returns a shared reference");
}


/* Help for a method name that does not exist on `type_name`: the closest
 * declared method ("did you mean 'upper'?"), else a list of the type's
 * methods, else NULL. Methods are the program's METHOD_DECLs for that type,
 * which include the stdlib's String / Int / Float wrappers. */
static int help_name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}
static const char *names_help(TypeCtx *ctx, const char *what, const char *owner,
                              const char **names, int n, const char *method) {
    if (n == 0) return NULL;
    int max_dist = strlen(method) <= 4 ? 1 : 2;
    const char *best = NULL; int best_d = max_dist + 1;
    for (int k = 0; k < n; k++) {
        int dd = iron_levenshtein(method, names[k], max_dist);
        if (dd < best_d) { best_d = dd; best = names[k]; }
    }
    /* `to_upper` for `upper`: one name containing the other is a match too. */
    if (!best) {
        for (int k = 0; k < n; k++)
            if (strlen(names[k]) >= 3 && (strstr(method, names[k]) || strstr(names[k], method))) {
                best = names[k]; break;
            }
    }
    if (best) return iron_did_you_mean(ctx->arena, best);
    qsort(names, (size_t)n, sizeof(names[0]), help_name_cmp);
    Iron_StrBuf sb = iron_strbuf_create(128);
    iron_strbuf_appendf(&sb, "%s of '%s': ", what, owner);
    int shown = n < 10 ? n : 10;
    for (int k = 0; k < shown; k++) iron_strbuf_appendf(&sb, "%s%s", k ? ", " : "", names[k]);
    if (n > shown) iron_strbuf_appendf(&sb, ", ... (%d in all)", n);
    const char *r = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    return r;
}

/* A type name declared twice, typically a user type named like a standard
 * library one (`object Box`): E0201 already reports it, and every use then
 * resolved to the other declaration, so "no field 'n' on type 'Box'"
 * followed at each use (#322). */
static bool type_name_declared_twice(TypeCtx *ctx, const char *name) {
    if (!ctx->program || !name) return false;
    /* Called for every field access, so the declarations are counted once
     * rather than walked per call (#1592). */
    int count = ctx->program->decl_count;
    if (count < ctx->type_names_counted) {
        shfree(ctx->type_name_counts);
        ctx->type_names_counted = 0;
    }
    for (int i = ctx->type_names_counted; i < count; i++) {
        Iron_Node *d = ctx->program->decls[i];
        const char *dn = NULL;
        if (!d) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL && !((Iron_ObjectDecl *)d)->is_patch)
            dn = ((Iron_ObjectDecl *)d)->name;
        else if (d->kind == IRON_NODE_ENUM_DECL) dn = ((Iron_EnumDecl *)d)->name;
        else if (d->kind == IRON_NODE_INTERFACE_DECL) dn = ((Iron_InterfaceDecl *)d)->name;
        if (!dn) continue;
        ptrdiff_t at = shgeti(ctx->type_name_counts, dn);
        if (at >= 0) ctx->type_name_counts[at].value++;
        else shput(ctx->type_name_counts, dn, 1);
    }
    ctx->type_names_counted = count;
    ptrdiff_t at = shgeti(ctx->type_name_counts, name);
    return at >= 0 && ctx->type_name_counts[at].value > 1;
}

static bool help_name_skipped(const char *name) {
    return name[0] == '_' || name[0] == '$' || strcmp(name, "init") == 0;
}

static void help_name_add_cap(const char **names, int *n, int cap, const char *name) {
    if (*n >= cap || help_name_skipped(name)) return;
    for (int k = 0; k < *n; k++) if (strcmp(names[k], name) == 0) return;
    names[(*n)++] = name;
}


static const char *method_help(TypeCtx *ctx, const char *type_name, const char *method) {
    if (!ctx || !ctx->program || !type_name || !method) return NULL;
    int mcount = 0;
    Iron_MethodDecl **ms = iron_method_index_type_methods(tc_methods(ctx), type_name, &mcount);
    /* Every method is a candidate: Tensor alone has more than a thousand
     * (the ml operators), and a cap would leave the later files' methods
     * out of the suggestion. */
    int pn = 0, pi = 0;
    const Iron_PrunedDecl *pd = iron_ml_pruned(&pn);
    int cap = mcount + pn;
    if (cap == 0) return NULL;
    const char **names = iron_arena_alloc(ctx->arena, sizeof(*names) * (size_t)cap, _Alignof(const char *));
    int n = 0;
    /* The ml operators the program does not name were left out of the
     * prelude (ml_prune.h): they are suggested as if they were there, in
     * the place of their file, so the help is the one the whole file
     * gives. The pruned files come before the others declaring methods of
     * their types (ml.iron, the program), in their prelude order. */
    for (int i = 0; i < mcount; i++) {
        Iron_MethodDecl *md = ms[i];
        int md_rank = pn > 0 ? iron_ml_pruned_file_rank(md->span.filename) : -1;
        for (; pi < pn; pi++) {
            int pr = iron_ml_pruned_file_rank(pd[pi].file);
            if (md_rank >= 0 && (pr > md_rank || (pr == md_rank && pd[pi].line >= md->span.line)))
                break;
            if (pd[pi].owner && strcmp(pd[pi].owner, type_name) == 0)
                help_name_add_cap(names, &n, cap, pd[pi].name);
        }
        if (md->is_init || md->is_drop || md->is_copy) continue;
        /* A no-op kept for source compatibility (String.release) is not a
         * suggestion: `reverse` was answered with "did you mean 'release'?". */
        if (md->doc_comment && strstr(md->doc_comment, "source compatibility")) continue;
        help_name_add_cap(names, &n, cap, md->method_name);
    }
    for (; pi < pn; pi++)
        if (pd[pi].owner && strcmp(pd[pi].owner, type_name) == 0)
            help_name_add_cap(names, &n, cap, pd[pi].name);
    return names_help(ctx, "methods", type_name, names, n, method);
}

/* As method_help, for the methods an interface declares. */
static const char *iface_method_help(TypeCtx *ctx, Iron_InterfaceDecl *iface, const char *method) {
    if (!iface || !method) return NULL;
    const char *names[256]; int n = 0;
    for (int i = 0; i < iface->method_count && n < 256; i++) {
        Iron_Node *m = iface->method_sigs[i];
        if (m && m->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)m)->name)
            names[n++] = ((Iron_FuncDecl *)m)->name;
    }
    return names_help(ctx, "methods", iface->name ? iface->name : "?", names, n, method);
}

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* ── Forward declarations ────────────────────────────────────────────────── */

static bool is_prelude_result(const Iron_Type *t);
static Iron_Type *check_expr(TypeCtx *ctx, Iron_Node *node);
static Iron_Type *check_expected_value(TypeCtx *ctx, Iron_Node *node,
                                            Iron_Type *expected);
static Iron_Type *check_expected(TypeCtx *ctx, Iron_Node **slot, Iron_Type *expected,
                                 const char *destination, bool call_parameter);
static void check_stmt(TypeCtx *ctx, Iron_Node *node);
static void check_block_stmts(TypeCtx *ctx, Iron_Node **stmts, int count);
static Iron_Type *resolve_type_annotation(TypeCtx *ctx, Iron_Node *ann_node);
static bool lambda_omits_types(const Iron_Node *n);
static void unify_generic(Iron_Node *ann_node, Iron_Type *actual,
                          Iron_Node **gps, int ngp, Iron_Type **bind);
static void unify_lambda_written_types(TypeCtx *ctx, Iron_Node *ann, Iron_Node *arg,
                                       Iron_Node **gps, int ngp, Iron_Type **bind);
/* Phase 28 ARENA-09 (Plan 28-03): transitive non-trivial-destructor walk. */
static bool arena_type_has_nontrivial_dtor(Iron_Type *t, TypeCtx *ctx,
                                           int depth);

/* Whether type t still has a part nothing decided (#1208): the type of
 * `null` itself, the missing type argument of a generic enum variant
 * without payload (`Mb.No` is an `Mb[<null>]`), the referent of `weak
 * null`, anywhere inside t. Such a value only gets its type from an
 * expected type; a binding that takes it as its own type cannot. *err is
 * set when t holds an error type: that error was reported already. */
static bool type_hole_scan(const Iron_Type *t, int depth, bool *err) {
    if (!t) return true;
    if (depth > 24) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULL:     return true;
        case IRON_TYPE_ERROR:    *err = true; return false;
        case IRON_TYPE_NULLABLE: return type_hole_scan(t->nullable.inner, depth + 1, err);
        case IRON_TYPE_RC:       return type_hole_scan(t->rc.inner, depth + 1, err);
        case IRON_TYPE_WEAK_RC:  return type_hole_scan(t->weak_rc.inner, depth + 1, err);
        case IRON_TYPE_ARRAY:    return type_hole_scan(t->array.elem, depth + 1, err);
        case IRON_TYPE_VIEW:     return t->view.elem && type_hole_scan(t->view.elem, depth + 1, err);
        case IRON_TYPE_PTR:      return t->ptr.pointee && type_hole_scan(t->ptr.pointee, depth + 1, err);
        case IRON_TYPE_TUPLE: {
            bool hole = false;
            for (int i = 0; i < t->tuple.elem_count; i++)
                hole |= type_hole_scan(t->tuple.elem_types[i], depth + 1, err);
            return hole;
        }
        case IRON_TYPE_ENUM: {
            bool hole = false;
            for (int i = 0; i < t->enu.type_arg_count; i++)
                hole |= !t->enu.type_args || type_hole_scan(t->enu.type_args[i], depth + 1, err);
            return hole;
        }
        case IRON_TYPE_FUNC: {
            bool hole = false;
            for (int i = 0; i < t->func.param_count; i++)
                hole |= t->func.param_types[i] &&
                        type_hole_scan(t->func.param_types[i], depth + 1, err);
            if (t->func.return_type) hole |= type_hole_scan(t->func.return_type, depth + 1, err);
            return hole;
        }
        case IRON_TYPE_OBJECT: {
            /* `Box.null()` with nothing to give it its element type */
            if (!t->object.elem && t->object.decl && t->object.decl->name &&
                strcmp(t->object.decl->name, "Box") == 0)
                return true;
            bool hole = false;
            if (t->object.elem) hole |= type_hole_scan(t->object.elem, depth + 1, err);
            if (t->object.elem2) hole |= type_hole_scan(t->object.elem2, depth + 1, err);
            Iron_Type **iargs = NULL;
            int iargc = 0;
            if (t->object.decl && t->object.decl->name &&
                iron_generics_instance_of(t->object.decl->name, &iargs, &iargc) && iargs)
                for (int i = 0; i < iargc; i++)
                    hole |= type_hole_scan(iargs[i], depth + 1, err);
            return hole;
        }
        default:
            return false;
    }
}

static bool type_has_hole(const Iron_Type *t) {
    bool err = false;
    return t && type_hole_scan(t, 0, &err) && !err;
}

/* ── Mangling helpers ────────────────────────────────────────────────────── */

/* Return the C-identifier-safe name component for a type when building a
 * monomorphized enum's mangled name.
 *
 * For primitives, return the plain name (e.g. "Int", "String").
 * For a monomorphized generic enum, strip the "Iron_" prefix from the
 * mangled_name (e.g. "Iron_Option_Int" -> "Option_Int").
 * For a non-generic enum, return the enum decl name.
 * This ensures nested generics like Result[Option[Int], String] produce
 * "Iron_Result_Option_Int_String" (valid C identifier). */
static const char *type_mangle_component(const Iron_Type *t, Iron_Arena *arena) {
    if (!t) return "unknown";
    switch ((int)(t->kind)) {
        case IRON_TYPE_INT:    return "Int";
        case IRON_TYPE_INT8:   return "Int8";
        case IRON_TYPE_INT16:  return "Int16";
        case IRON_TYPE_INT32:  return "Int32";
        case IRON_TYPE_INT64:  return "Int64";
        case IRON_TYPE_UINT:   return "UInt";
        case IRON_TYPE_UINT8:  return "UInt8";
        case IRON_TYPE_UINT16: return "UInt16";
        case IRON_TYPE_UINT32: return "UInt32";
        case IRON_TYPE_UINT64: return "UInt64";
        case IRON_TYPE_FLOAT:  return "Float";
        case IRON_TYPE_FLOAT32: return "Float32";
        case IRON_TYPE_FLOAT64: return "Float64";
        case IRON_TYPE_BOOL:   return "Bool";
        case IRON_TYPE_STRING: return "String";
        case IRON_TYPE_VOID:   return "void";
        case IRON_TYPE_ENUM:
            if (t->enu.mangled_name) {
                /* Strip "Iron_" prefix: "Iron_Option_Int" -> "Option_Int" */
                const char *mn = t->enu.mangled_name;
                if (strncmp(mn, "Iron_", 5) == 0) return mn + 5;
                return mn;
            }
            if (t->enu.decl) return t->enu.decl->name;
            return "Enum";
        /* -Wswitch-enum opt-out: composite kinds (OBJECT, INTERFACE, ARRAY,
         * NULLABLE, FUNC, TUPLE, POINTER, ERROR, NULL) flow through the
         * iron_type_to_string fallback which already handles each variant. */
        default:
            /* Fallback: iron_type_to_string with every character a C
             * identifier cannot hold replaced (`rc Pt`, `[Int]`, `Int?`
             * went into the enum's C name verbatim). */
        {
            const char *s = iron_type_for_mangling(t, arena);
            if (!s) return "unknown";
            size_t n = strlen(s);
            char *o = (char *)iron_arena_alloc(arena, n + 1, 1);
            if (!o) return "unknown";
            size_t k = 0;
            for (size_t i = 0; i < n; i++) {
                char c = s[i];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_')
                    o[k++] = c;
                else if (c == '[') o[k++] = 'L';
                else if (c == '?') o[k++] = 'N';
                else if (c == ']') continue;
                else o[k++] = '_';
            }
            o[k] = '\0';
            return o;
        }
    }
}

/* ── ADT helpers ─────────────────────────────────────────────────────────── */

/* Find variant index by name in an enum declaration. Returns -1 if not found. */
static int find_variant_index(Iron_EnumDecl *ed, const char *name) {
    for (int i = 0; i < ed->variant_count; i++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
        if (strcmp(ev->name, name) == 0) return i;
    }
    return -1;
}

/* ── Scope helpers ───────────────────────────────────────────────────────── */

static void tc_push_scope(TypeCtx *ctx, Iron_ScopeKind kind) {
    ctx->current_scope = iron_scope_create(ctx->arena, ctx->current_scope, kind);
}

static void tc_pop_scope(TypeCtx *ctx) {
    if (ctx->current_scope && ctx->current_scope->parent) {
        ctx->current_scope = ctx->current_scope->parent;
    }
}

/* Define a symbol in the type-checker's current scope.
 * Silently ignores duplicates (resolver already reported those). */
static Iron_Symbol *tc_define(TypeCtx *ctx, const char *name, Iron_SymbolKind kind,
                               Iron_Node *decl, Iron_Span span,
                               bool is_mutable, Iron_Type *type) {
    Iron_Symbol *sym = iron_symbol_create(ctx->arena, name, kind, decl, span);
    sym->is_mutable = is_mutable;
    sym->type = type;
    /* A body binding may shadow a parameter (manual 4.1; the resolver puts
     * the body in a scope of its own and code generation uses the new
     * binding). This checker runs the body in the parameters' scope, where
     * the define failed and later uses kept the parameter's type (#546):
     * the new binding replaces the entry. A true duplicate in one block is
     * the resolver's E0201. */
    if (!iron_scope_define(ctx->current_scope, ctx->arena, sym) && name)
        shput(ctx->current_scope->symbols, (char *)name, sym);
    /* A new binding is not the narrowed one it shadows. */
    if (name && ctx->narrowed) (void)shdel(ctx->narrowed, name);
    return sym;
}

/* Look up a symbol in the type-checker's scope chain. */
static Iron_Symbol *tc_lookup(TypeCtx *ctx, const char *name) {
    return iron_scope_lookup(ctx->current_scope, name);
}

/* A type name where a value goes (`a * Int`, `val t = Int`, `"{String}"`):
 * it has no value, and the C read an undeclared Iron_Int. A local named
 * like a type shadows it. */
static void reject_type_as_value(TypeCtx *ctx, Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return;
    Iron_Ident *id = (Iron_Ident *)n;
    if (!id->resolved_sym || !id->name ||
        (id->resolved_sym->sym_kind != IRON_SYM_TYPE &&
         id->resolved_sym->sym_kind != IRON_SYM_ENUM))
        return;
    Iron_Symbol *s = iron_scope_lookup(ctx->current_scope, id->name);
    if (s && (s->sym_kind == IRON_SYM_VARIABLE || s->sym_kind == IRON_SYM_PARAM)) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "'%s' is a type, not a value", id->name);
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, n->span, msg, NULL);
}

/* Phase 18 PARM-03: derive whether an argument expression yields a
 * mutable source.
 *
 * Walks IRON_NODE_IDENT and IRON_NODE_FIELD_ACCESS chains; every other
 * expression kind is conservatively NOT mutable (literals, calls, binops,
 * unary, casts, lambdas, struct/list/map literals are all rvalues).
 *
 * For a FIELD_ACCESS, both (a) the named field's is_var bit AND (b) the
 * root binding's is_mutable must be true — a `var` field on a `val`-rooted
 * object is still effectively immutable; a `val` field on a `var`-rooted
 * object is also immutable (the field's storage class wins).
 *
 * Mirrors the chain walk pattern at typecheck.c:4075-4095 (Phase 80
 * MUT-03 / Phase 17 VAL-03). IRON_TYPE_RC unwrapping handles `rc Box`
 * receivers transparently. */
/* Mutating a binding or passing it to a var parameter requires mutable storage. */
static void mark_requires_mutable(TypeCtx *ctx, Iron_Node *expr) {
    Iron_Node *cur = expr;
    while (cur && (cur->kind == IRON_NODE_FIELD_ACCESS || cur->kind == IRON_NODE_INDEX)) {
        cur = cur->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)cur)->object
                                                  : ((Iron_IndexExpr *)cur)->object;
    }
    if (!cur || cur->kind != IRON_NODE_IDENT) return;
    Iron_Ident *id = (Iron_Ident *)cur;
    Iron_Symbol *sym = id->resolved_sym;
    if (!sym && id->name) sym = tc_lookup(ctx, id->name);
    if (!sym || !sym->decl_node) return;
    if (sym->decl_node->kind == IRON_NODE_VAR_DECL) {
        ((Iron_VarDecl *)sym->decl_node)->requires_mutable = true;
    } else if (sym->decl_node->kind == IRON_NODE_PARAM) {
        ((Iron_Param *)sym->decl_node)->requires_mutable = true;
    }
}

static bool type_is_rc_list(const Iron_Type *t);
static bool arg_source_is_mutable(TypeCtx *ctx, Iron_Node *arg) {
    if (!arg) return false;
    switch ((int)arg->kind) {
        case IRON_NODE_IDENT: {
            Iron_Ident *id = (Iron_Ident *)arg;
            if (id->resolved_type && id->resolved_type->kind == IRON_TYPE_RC) return true;
            if (id->resolved_sym) return id->resolved_sym->is_mutable;
            Iron_Symbol *s = id->name ? tc_lookup(ctx, id->name) : NULL;
            return s ? s->is_mutable : false;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)arg;
            /* Field-level mutability: walk obj's resolved_type → ObjectDecl,
             * find the field, check is_var. Combined with root-binding
             * mutability (recursive). Both must be mutable for the source
             * to count as mutable. */
            Iron_Type *obj_ty = fa->object
                ? ((Iron_ExprNode *)fa->object)->resolved_type : NULL;
            bool through_rc = obj_ty && obj_ty->kind == IRON_TYPE_RC;
            /* The list of an `rc [T]` handle is shared and mutable through
             * every handle (#174). */
            if (through_rc && type_is_rc_list(obj_ty) && fa->field &&
                strcmp(fa->field, "items") == 0)
                return true;
            if (through_rc) obj_ty = obj_ty->rc.inner;
            if (obj_ty && obj_ty->kind == IRON_TYPE_PTR) {
                /* Only an unchecked pointer can lend a mutable field. */
                bool writable = obj_ty->ptr.is_unchecked;
                Iron_Type *pt = obj_ty->ptr.pointee;
                if (pt && pt->kind == IRON_TYPE_OBJECT && pt->object.decl) {
                    Iron_ObjectDecl *pod = pt->object.decl;
                    for (int fi = 0; fi < pod->field_count; fi++) {
                        Iron_Field *f = (Iron_Field *)pod->fields[fi];
                        if (f && f->name && fa->field && strcmp(f->name, fa->field) == 0)
                            return writable && f->is_var;
                    }
                }
                return false;
            }
            bool field_mut = false;
            if (obj_ty && obj_ty->kind == IRON_TYPE_OBJECT && obj_ty->object.decl) {
                Iron_ObjectDecl *od = obj_ty->object.decl;
                for (int fi = 0; fi < od->field_count; fi++) {
                    Iron_Field *f = (Iron_Field *)od->fields[fi];
                    if (f && f->name && fa->field &&
                        strcmp(f->name, fa->field) == 0) {
                        field_mut = f->is_var;
                        break;
                    }
                }
            }
            return field_mut && (through_rc || arg_source_is_mutable(ctx, fa->object));
        }
        case IRON_NODE_INDEX: {
            /* An element is as mutable as the list or array holding it. */
            Iron_IndexExpr *ix = (Iron_IndexExpr *)arg;
            Iron_Type *ot = ix->object ? ((Iron_ExprNode *)ix->object)->resolved_type : NULL;
            if (ot && ot->kind == IRON_TYPE_PTR) return ot->ptr.is_unchecked;
            return arg_source_is_mutable(ctx, ix->object);
        }
        /* Calls, literals, binops, unary, struct-literal, list-literal,
         * map-literal, casts, lambdas — all rvalues, not mutable sources. */
        default:
            return false;
    }
}

/* Mutating a list or array (a mutator method, an element write, or a
 * field write inside an element) needs a mutable path to it: a `var`
 * binding or parameter, `var` fields, an unchecked pointer or an rc handle.
 * `val` means immutable for lists as for objects (#174). */
/* Does object `od` implement interface `iface_name` (its impl list,
 * patch conformance included)? */
static bool object_implements(const Iron_ObjectDecl *od, const char *iface_name) {
    if (!od || !iface_name) return false;
    for (int i = 0; i < od->implements_count; i++)
        if (od->implements_names[i] && strcmp(od->implements_names[i], iface_name) == 0)
            return true;
    return false;
}

static Iron_Type *narrowing_get(TypeCtx *ctx, const char *name);
static Iron_Symbol *tc_lookup(TypeCtx *ctx, const char *name);
static void emit_error(TypeCtx *ctx, int code, Iron_Span span,
                       const char *msg, const char *suggestion);

/* A binding narrowed by `x is T` (#179) is read through a view of its
 * payload. A view of an implementor is the payload itself, so writes reach
 * the binding (and the usual mutability rules apply); a view of another
 * interface is a copy, so writes through it are rejected instead of being
 * lost. Returns true (and reports) when `root` (the root of a field /
 * receiver chain) is such a copy. */
static bool reject_narrowed_view_write(TypeCtx *ctx, Iron_Node *root, Iron_Span span) {
    while (root && root->kind == IRON_NODE_FIELD_ACCESS)
        root = ((Iron_FieldAccess *)root)->object;
    if (!root || root->kind != IRON_NODE_IDENT) return false;
    Iron_Ident *id = (Iron_Ident *)root;
    Iron_Type *view = id->name ? narrowing_get(ctx, id->name) : NULL;
    if (!view || view->kind != IRON_TYPE_INTERFACE) return false;
    Iron_Symbol *sym = tc_lookup(ctx, id->name);
    if (!sym || !sym->type) sym = id->resolved_sym;
    if (!sym || !sym->type) return false;
    Iron_Type *st = sym->type->kind == IRON_TYPE_NULLABLE ? sym->type->nullable.inner
                                                         : sym->type;
    if (!st || st->kind != IRON_TYPE_INTERFACE) return false;
    /* `x != null` on an `I?` narrows to I itself: no copy, no type test. */
    if (iron_type_equals(view, st)) return false;
    char msg[256];
    snprintf(msg, sizeof(msg),
             "cannot modify '%s' through an interface type test: it is a read-only view here",
             id->name);
    emit_error(ctx, IRON_ERR_UNSUPPORTED_TYPE_TEST, span, msg,
               "assign the whole binding instead (for example `x = updated`)");
    return true;
}

/* The implementor named by a type match arm: `Circle(c)` (a pattern
 * without an enum qualifier) or a bare `Circle`. */
static const char *type_match_arm_name(Iron_MatchCase *mc) {
    if (!mc || !mc->pattern) return NULL;
    if (mc->pattern->kind == IRON_NODE_PATTERN) {
        Iron_Pattern *p = (Iron_Pattern *)mc->pattern;
        return p->enum_name ? NULL : p->variant_name;
    }
    if (mc->pattern->kind == IRON_NODE_IDENT) return ((Iron_Ident *)mc->pattern)->name;
    return NULL;
}

/* Does object `type_name` declare a callable method `name` (the copy /
 * drop hooks are not callable methods)? */
static bool object_declares_method(TypeCtx *ctx, const char *type_name,
                                   const char *name) {
    if (!ctx->program || !type_name) return false;
    int n = 0;
    Iron_MethodDecl **ms = iron_method_index_methods(tc_methods(ctx), type_name, name, &n);
    for (int i = 0; i < n; i++)
        if (!ms[i]->is_copy && !ms[i]->is_drop) return true;
    return false;
}

/* The Channel, Mutex or RWLock a `shared` handle holds, or NULL. */
static Iron_Type *shared_resource_inner(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_RC) return NULL;
    Iron_Type *in = t->rc.inner;
    if (!in || in->kind != IRON_TYPE_OBJECT || !in->object.decl || !in->object.decl->name)
        return NULL;
    const char *n = in->object.decl->name;
    return strcmp(n, "Channel") == 0 || strcmp(n, "Mutex") == 0 || strcmp(n, "RWLock") == 0
               ? in : NULL;
}

static void emit_error(TypeCtx *ctx, int code, Iron_Span span,
                       const char *msg, const char *suggestion);
/* A lambda's parameter cannot be declared `var` (E0395): the E0266 advice
 * to add `var` would only trade one error for another. */
#define LAMBDA_PARAM_READ_ONLY_HELP \
    "a lambda's parameters are read-only and cannot be declared `var`"
static bool sym_is_lambda_param(const Iron_Symbol *s) {
    return s && s->sym_kind == IRON_SYM_PARAM && s->decl_node &&
           s->decl_node->kind == IRON_NODE_PARAM &&
           ((const Iron_Param *)s->decl_node)->of_lambda;
}
#define PURE_PARAM_WRITE_HELP \
    "a pure method changes nothing its caller can see: return the new value, or drop `pure`"
/* E0243: a `pure` method changes nothing its caller can see, so it may not
 * write one of its parameters. `place` is a place the surrounding
 * construct writes (an assignment target, the receiver of a call that
 * changes it, an argument given to a `var` parameter). It is a write of
 * the parameter when the place is the parameter itself or a field or an
 * element inside it. Past a `shared` or `weak` handle, a pointer or a
 * view the place is another object, which the parameter only refers to.
 * A read-only parameter is left to E0266 / E0267, and `self` to E0244. */
static void check_pure_param_write(TypeCtx *ctx, Iron_Node *place, Iron_Span span) {
    if (!ctx->in_pure_method || ctx->in_synth_accessor) return;
    Iron_Node *cur = place;
    while (cur && (cur->kind == IRON_NODE_FIELD_ACCESS || cur->kind == IRON_NODE_INDEX)) {
        cur = cur->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)cur)->object
                                                  : ((Iron_IndexExpr *)cur)->object;
        Iron_Type *t = cur ? ((Iron_ExprNode *)cur)->resolved_type : NULL;
        if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC ||
                  t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW))
            return;
    }
    if (!cur || cur->kind != IRON_NODE_IDENT) return;
    Iron_Ident *id = (Iron_Ident *)cur;
    if (!id->name || strcmp(id->name, "self") == 0) return;
    Iron_Symbol *sym = tc_lookup(ctx, id->name);
    if (!sym) sym = id->resolved_sym;
    if (!sym || sym->sym_kind != IRON_SYM_PARAM || !sym->is_mutable) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "cannot write parameter '%s' in pure method", id->name);
    emit_error(ctx, IRON_ERR_PURE_PARAM_WRITE, span, msg, PURE_PARAM_WRITE_HELP);
}
static void check_array_mutable(TypeCtx *ctx, Iron_Node *place, Iron_Span span,
                                const char *what) {
    if (!place || arg_source_is_mutable(ctx, place)) {
        if (place) {
            mark_requires_mutable(ctx, place);
            check_pure_param_write(ctx, place, span);
        }
        return;
    }
    Iron_Symbol *root = iron_walk_to_root_binding(place);
    char msg[256];
    if (root && root->sym_kind == IRON_SYM_PARAM) {
        snprintf(msg, sizeof(msg), "cannot %s read-only parameter '%s'", what,
                 root->name ? root->name : "");
        emit_error(ctx, IRON_ERR_PARM_READ_ONLY, span, msg,
                   sym_is_lambda_param(root) ? LAMBDA_PARAM_READ_ONLY_HELP
                   : "add 'var' modifier to grant in-body mutation: 'var <name>: T'");
    } else {
        snprintf(msg, sizeof(msg), "cannot %s an immutable list", what);
        /* No binding to declare `var` (#322): the list is the result of a
         * call. A map's get() hands out a copy (manual 9.10), so a change
         * to it would be lost. */
        const char *help = root && sym_is_loop_var(root) ? LOOP_VAR_MUT_HELP
                                                         : "declare it with 'var'";
        if (!root) {
            const char *mname = place->kind == IRON_NODE_METHOD_CALL
                                    ? ((Iron_MethodCallExpr *)place)->method : NULL;
            help = mname && (strcmp(mname, "get") == 0 || strcmp(mname, "get_or") == 0)
                ? "get() returns a copy, so the change would be lost: write "
                  "`var v = m.get(k)`, change v, then `m.put(k, v)`"
                : "it is the result of a call, a temporary: bind it first, `var v = ...`";
        }
        emit_error(ctx, IRON_ERR_MUT_CALL_ON_VAL, span, msg, help);
    }
}

/* Phase 20 PTR-07 (Plan 20-02a): true when `expr` is a syntactic lvalue
 * (named binding, field, or array element). Auto-address insertion targets
 * only these, and they are the only assignment targets (E0389, #1814).
 * Function-call results, literals, binops, tuples, slices and explicit `&`
 * are all rvalues. */
static bool is_lvalue_expression(const Iron_Node *expr) {
    if (!expr) return false;
    switch ((int)expr->kind) {
        case IRON_NODE_IDENT:        return true;
        case IRON_NODE_FIELD_ACCESS: return true;
        case IRON_NODE_INDEX:        return true;
        default:                     return false;
    }
}

/* An address into an inline field or fixed array inside a growable list
 * moves with the outer element too. Walk the whole storage path, rather
 * than checking only an immediate index operand (#680). */
static bool address_roots_in_growable_list(Iron_Node *expr) {
    while (expr) {
        if (expr->kind == IRON_NODE_FIELD_ACCESS) {
            /* A place reached through a pointer or an rc handle kept in an
             * element is not stored in the list. */
            Iron_Node *fo = ((Iron_FieldAccess *)expr)->object;
            Iron_Type *ft = fo ? ((Iron_ExprNode *)fo)->resolved_type : NULL;
            if (ft && (ft->kind == IRON_TYPE_PTR || ft->kind == IRON_TYPE_RC)) return false;
            expr = fo;
        } else if (expr->kind == IRON_NODE_INDEX) {
            Iron_Node *obj = ((Iron_IndexExpr *)expr)->object;
            Iron_Type *t = obj ? ((Iron_ExprNode *)obj)->resolved_type : NULL;
            if (t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 &&
                !t->array.is_bounded) return true;
            expr = obj;
        } else {
            return false;
        }
    }
    return false;
}

/* Follow inline storage to its owner. A pointer or rc field lives in
 * the pointee even when the handle expression itself is temporary. */
static bool addressable_place(const Iron_Node *place) {
    while (place && (place->kind == IRON_NODE_FIELD_ACCESS || place->kind == IRON_NODE_INDEX)) {
        bool field = place->kind == IRON_NODE_FIELD_ACCESS;
        place = field ? ((const Iron_FieldAccess *)place)->object
                      : ((const Iron_IndexExpr *)place)->object;
        const Iron_Type *t = place ? ((const Iron_ExprNode *)place)->resolved_type : NULL;
        if (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC)) return true;
        if (!field && t && (t->kind == IRON_TYPE_SIMD || t->kind == IRON_TYPE_STRING)) return false;
    }
    if (!place || place->kind != IRON_NODE_IDENT) return false;
    Iron_Symbol *sym = ((const Iron_Ident *)place)->resolved_sym;
    return !sym || sym->sym_kind == IRON_SYM_VARIABLE || sym->sym_kind == IRON_SYM_PARAM ||
           sym->sym_kind == IRON_SYM_FIELD;
}

/* Phase 20 PTR-10 (Plan 20-02a): walk a chain of FIELD_ACCESS / INDEX
 * back to the rooted IRON_NODE_IDENT and return its resolved Iron_Symbol.
 * Used by (a) PTR-10 stack-escape detection at IRON_NODE_RETURN to ask
 * "is this an address of a stack-local?", and (b) mark_takes_local_addr
 * walker (analyzer.c) to flag functions whose body addresses any local.
 * Returns NULL if the chain doesn't terminate at an Iron_Ident or if the
 * ident has no resolved_sym (resolver error path). */
Iron_Symbol *iron_walk_to_root_binding(Iron_Node *expr) {
    while (expr) {
        switch ((int)expr->kind) {
            case IRON_NODE_IDENT: {
                Iron_Ident *id = (Iron_Ident *)expr;
                return id->resolved_sym;
            }
            case IRON_NODE_FIELD_ACCESS:
                expr = ((Iron_FieldAccess *)expr)->object;
                break;
            case IRON_NODE_INDEX:
                expr = ((Iron_IndexExpr *)expr)->object;
                break;
            default:
                return NULL;
        }
    }
    return NULL;
}

/* Phase 20 PTR-10: returns true when `sym` represents a stack-local
 * variable (val/var binding inside a function body). Resolver tags such
 * bindings with sym_kind == IRON_SYM_VARIABLE and sets the symbol on the
 * function's local scope; top-level globals share IRON_SYM_VARIABLE but
 * live on the global scope. We discriminate via decl_node->kind: stack
 * locals come from IRON_NODE_VAL_DECL / IRON_NODE_VAR_DECL inside a
 * function, AND parameters (IRON_SYM_PARAM) are also stack-resident.
 *
 * For the conservative whole-function pessimistic detection (Pitfall 6),
 * any IRON_SYM_VARIABLE or IRON_SYM_PARAM source counts. Top-level
 * globals are excluded because their addresses (when supported in a
 * later phase) carry static-storage-duration generation, not stack. */
static bool sym_is_stack_local(const Iron_Symbol *sym) {
    if (!sym) return false;
    if (sym->sym_kind == IRON_SYM_PARAM) return true;
    if (sym->sym_kind != IRON_SYM_VARIABLE) return false;
    /* IRON_SYM_VARIABLE: differentiate top-level globals (decl from
     * top-level VAL_DECL / VAR_DECL but resolver registers in global
     * scope) vs locals (registered in function scope). The resolver
     * does not currently expose `scope_kind` on the symbol; use
     * decl_node->kind as a proxy — IRON_NODE_VAL_DECL / VAR_DECL are
     * the only decl kinds that produce IRON_SYM_VARIABLE. Conservative
     * choice: treat ALL IRON_SYM_VARIABLE as stack locals for PTR-10
     * (matches CONTEXT.md "whole-function pessimistic" lock). Top-level
     * globals are not common enough to matter, and the runtime panic
     * path (Plan 20-02b) is the safety net regardless. */
    return true;
}

static void report_private_enum(TypeCtx *ctx, Iron_EnumDecl *ed, Iron_Span use_span);

/* Recursively define binding variables from a pattern into the current scope.
 * enum_type: the Iron_Type of the enum being matched by this pattern.
 * pattern_node: the Iron_Pattern AST node. */
static void tc_define_pattern_bindings(TypeCtx *ctx,
                                        Iron_Type *enum_type,
                                        Iron_Node *pattern_node) {
    if (!pattern_node || pattern_node->kind != IRON_NODE_PATTERN) return;
    Iron_Pattern *pat = (Iron_Pattern *)pattern_node;

    /* A subject that failed to check (reported already): the bindings take
     * the error type, not the payload types of the enum the pattern names,
     * which for a generic enum are its type parameters (`T`, #1260). */
    if (enum_type && enum_type->kind == IRON_TYPE_ERROR) {
        for (int j = 0; j < pat->binding_count; j++) {
            const char *bname = pat->binding_names ? pat->binding_names[j] : NULL;
            Iron_Node *nested = pat->nested_patterns ? pat->nested_patterns[j] : NULL;
            if (bname)
                tc_define(ctx, bname, IRON_SYM_VARIABLE, pattern_node, pat->span, false,
                          enum_type);
            else if (nested)
                tc_define_pattern_bindings(ctx, enum_type, nested);
        }
        return;
    }

    Iron_EnumDecl *ed = NULL;
    Iron_Type     *pat_enum_type = enum_type;

    /* If the pattern names its own enum (e.g. Inner.Val(n)), resolve by name.
     * When it names the scrutinee's own enum, keep the scrutinee's type: for
     * a generic enum that is the instantiation (Opt[Int]) whose payload
     * types are substituted, while the global symbol is the generic decl
     * whose payloads are the bare type parameters. */
    bool names_scrutinee_enum =
        pat->enum_name && enum_type && enum_type->kind == IRON_TYPE_ENUM &&
        enum_type->enu.decl && enum_type->enu.decl->name &&
        strcmp(enum_type->enu.decl->name, pat->enum_name) == 0;
    if (pat->enum_name && !names_scrutinee_enum) {
        Iron_Symbol *esym = iron_scope_lookup(ctx->global_scope, pat->enum_name);
        if (esym && esym->type && esym->type->kind == IRON_TYPE_ENUM) {
            pat_enum_type = esym->type;
        }
    }
    if (pat_enum_type && pat_enum_type->kind == IRON_TYPE_ENUM) {
        ed = pat_enum_type->enu.decl;
    }
    if (!ed) return;
    report_private_enum(ctx, ed, pat->span);

    int vi = find_variant_index(ed, pat->variant_name);
    if (vi < 0) return;

    /* Pattern arity, at every depth (#1548): the number of bindings must
     * equal the payload count of the variant the pattern names. Checked
     * against the declaration, before the payload types are needed, so an
     * enum without payloads (no variant_payload_types) is checked too. With
     * a wrong count the bindings that exist are still defined and nested
     * patterns still visited, so a mistake deeper down is reported as well. */
    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];
    if (pat->binding_count != ev->payload_count) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s expects %d field(s) but pattern has %d",
                 pat->variant_name, ev->payload_count, pat->binding_count);
        emit_error(ctx, IRON_ERR_PATTERN_ARITY, pat->span, msg, NULL);
    }
    if (!pat_enum_type->enu.variant_payload_types) return;

    Iron_Type **ptypes = pat_enum_type->enu.variant_payload_types[vi];
    for (int j = 0; j < pat->binding_count && j < ev->payload_count; j++) {
        const char *bname = pat->binding_names ? pat->binding_names[j] : NULL;
        Iron_Node  *nested = (pat->nested_patterns && pat->nested_patterns[j])
                              ? pat->nested_patterns[j] : NULL;
        if (bname) {
            /* Simple binding: define variable with payload type */
            Iron_Type *btype = (ptypes && ptypes[j]) ? ptypes[j]
                               : iron_type_make_primitive(IRON_TYPE_ERROR);
            /* The payload of `Ok` in a Result[Void, E]: nothing to bind. */
            if (btype->kind == IRON_TYPE_VOID) {
                report_void(ctx, pat->span, VOID_HELP_BIND);
                btype = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            tc_define(ctx, bname, IRON_SYM_VARIABLE, pattern_node, pat->span,
                      /*is_mutable=*/false, btype);
        } else if (nested) {
            /* A nested pattern binds the inner payload but the arm is
             * selected on the outer tag alone, so it is only sound when
             * the inner enum has a single variant (nothing to test). */
            Iron_Type *payload_type = (ptypes && ptypes[j]) ? ptypes[j] : NULL;
            /* A Void payload has nothing to take apart either. */
            if (payload_type && payload_type->kind == IRON_TYPE_VOID) {
                report_void(ctx, nested->span, VOID_HELP_BIND);
                tc_define_pattern_bindings(ctx, iron_type_make_primitive(IRON_TYPE_ERROR),
                                           nested);
                continue;
            }
            /* The nested pattern must be a variant of the payload's own enum
             * (#1544). It always writes its enum (the parser only nests
             * `Upper.`), and the recursion below would otherwise resolve it
             * by that name and ignore the payload type. Compared by
             * declaration name, as names_scrutinee_enum does, so an instance
             * of a generic enum matches its declaration. */
            if (payload_type && payload_type->kind != IRON_TYPE_ERROR &&
                nested->kind == IRON_NODE_PATTERN) {
                Iron_Pattern *np = (Iron_Pattern *)nested;
                bool same = payload_type->kind == IRON_TYPE_ENUM &&
                    payload_type->enu.decl && payload_type->enu.decl->name &&
                    np->enum_name &&
                    strcmp(payload_type->enu.decl->name, np->enum_name) == 0;
                if (!same) {
                    const char *have = iron_type_to_string(payload_type, ctx->arena);
                    char msg[512];
                    snprintf(msg, sizeof(msg),
                             "nested pattern is a variant of '%s' but the payload has type '%s'",
                             np->enum_name ? np->enum_name : "?", have ? have : "?");
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, nested->span, msg,
                               "bind the payload to a name, or skip it with `_`");
                    tc_define_pattern_bindings(ctx, iron_type_make_primitive(IRON_TYPE_ERROR),
                                               nested);
                    continue;
                }
            }
            if (payload_type && payload_type->kind == IRON_TYPE_ENUM &&
                payload_type->enu.decl && payload_type->enu.decl->variant_count > 1) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "nested pattern on '%s' is not tested at run time: the enum has %d variants",
                         payload_type->enu.decl->name ? payload_type->enu.decl->name : "?",
                         payload_type->enu.decl->variant_count);
                emit_error(ctx, IRON_ERR_NESTED_PATTERN, nested->span, msg,
                           "bind the payload and match on it inside the arm");
            }
            tc_define_pattern_bindings(ctx, payload_type, nested);
        }
        /* else: wildcard _ — no binding */
    }
}


/* True when t is, or contains, a generic type parameter. Method arguments
 * against such parameters are not checked here: that needs the call's
 * type arguments, which generic method support does not infer yet. */
static bool type_mentions_generic(const Iron_Type *t) {
    for (int guard = 0; t && guard < 32; guard++) {
        switch ((int)t->kind) {
        case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_ARRAY:    t = t->array.elem; break;
        case IRON_TYPE_NULLABLE: t = t->nullable.inner; break;
        case IRON_TYPE_RC:       t = t->rc.inner; break;
        case IRON_TYPE_PTR:      t = t->ptr.pointee; break;
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                if (type_mentions_generic(t->func.param_types[i])) return true;
            t = t->func.return_type;
            break;
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                if (type_mentions_generic(t->enu.type_args[i])) return true;
            return false;
        /* -Wswitch-enum opt-out: leaf types carry no type parameters. */
        default: return false;
        }
    }
    return false;
}

/* True when t is, or contains, a type not resolved yet (`[Mb[<error>]]`
 * while `Gb[Bool]`, Mb's argument, is instantiated in a later round). */
static bool type_mentions_error(const Iron_Type *t, int depth) {
    if (!t) return true;
    if (depth > 32) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_ERROR:    return true;
    case IRON_TYPE_ARRAY:    return type_mentions_error(t->array.elem, depth + 1);
    case IRON_TYPE_NULLABLE: return type_mentions_error(t->nullable.inner, depth + 1);
    case IRON_TYPE_RC:       return type_mentions_error(t->rc.inner, depth + 1);
    case IRON_TYPE_WEAK_RC:  return type_mentions_error(t->weak_rc.inner, depth + 1);
    case IRON_TYPE_PTR:      return type_mentions_error(t->ptr.pointee, depth + 1);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (type_mentions_error(t->tuple.elem_types[i], depth + 1)) return true;
        return false;
    case IRON_TYPE_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            if (type_mentions_error(t->func.param_types[i], depth + 1)) return true;
        return t->func.return_type && type_mentions_error(t->func.return_type, depth + 1);
    case IRON_TYPE_ENUM:
        for (int i = 0; i < t->enu.type_arg_count; i++)
            if (type_mentions_error(t->enu.type_args[i], depth + 1)) return true;
        return false;
    case IRON_TYPE_OBJECT:
        return (t->object.elem && type_mentions_error(t->object.elem, depth + 1)) ||
               (t->object.elem2 && type_mentions_error(t->object.elem2, depth + 1));
    /* -Wswitch-enum opt-out: the other kinds hold no type. */
    default: return false;
    }
}

/* ── Diagnostic helpers ──────────────────────────────────────────────────── */

static void emit_error(TypeCtx *ctx, int code, Iron_Span span,
                       const char *msg, const char *suggestion) {
    /* A generic instance is named as written (`Bag[Int]`), not by its
     * mangled name (`Bag__Int`), in every message and help. */
    const char *pm = iron_generics_prettify(msg, ctx->arena);
    if (pm) msg = pm;
    const char *ps = suggestion ? iron_generics_prettify(suggestion, ctx->arena) : NULL;
    if (ps) suggestion = ps;
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (typecheck.c:emit_error msg) */ msg_copy = "analyzer error"; }
    const char *sug_copy = NULL;
    if (suggestion) {
        sug_copy = iron_arena_strdup(ctx->arena, suggestion, strlen(suggestion));
        if (!sug_copy) { /* HARD-09 REPLACE (typecheck.c:emit_error suggestion) */ sug_copy = NULL; }
    }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, code, span,
                   msg_copy, sug_copy);
}

static bool types_assignable(const Iron_Type *decl_t, const Iron_Type *init_t);
static bool fold_constant_u64(const Iron_Node *node, unsigned long long *out, int depth);
static bool is_int_literal_narrowing(const Iron_Type *decl_t, const Iron_Type *init_t,
                                     const Iron_Node *init_node);
static bool try_get_constant_int(Iron_Node *node, long long *out);
static bool is_integer_kind(const Iron_Type *t);
static bool array_lit_elems_fit(TypeCtx *ctx, Iron_Type *elem, Iron_ArrayLit *al);

/* `[T; <=N]` initialized with a list literal: the literal becomes the
 * bounded vector (it used to stay a dynamic list, so `= []` emitted a list
 * assigned to a bounded-vector struct and `= [1, 2]` was a type error).
 * Elements must match T and there may be at most N of them. Returns the
 * type the initializer now has. */
static Iron_Type *type_bounded_vector_literal(TypeCtx *ctx, Iron_Type *decl_type,
                                             Iron_Type *init_type, Iron_Node *init) {
    if (!decl_type || !init_type || !init || init->kind != IRON_NODE_ARRAY_LIT)
        return init_type;
    /* `val xs: [Iface] = [A(1)]`: a literal whose elements all implement
     * the interface is an interface list (a literal mixing two implementors
     * was already inferred that way; one with a single implementor was
     * typed [A] and rejected). */
    if (decl_type->kind == IRON_TYPE_ARRAY && !decl_type->array.is_bounded &&
        decl_type->array.size < 0 && decl_type->array.elem &&
        decl_type->array.elem->kind == IRON_TYPE_INTERFACE &&
        init_type->kind == IRON_TYPE_ARRAY && init_type->array.elem &&
        init_type->array.elem->kind != IRON_TYPE_INTERFACE) {
        Iron_ArrayLit *ial = (Iron_ArrayLit *)init;
        for (int i = 0; i < ial->element_count; i++) {
            Iron_Node *e = ial->elements[i];
            Iron_Type *et = e ? ((Iron_ExprNode *)e)->resolved_type : NULL;
            if (!et || !types_assignable(decl_type->array.elem, et)) return init_type;
        }
        ial->resolved_type = decl_type;
        return decl_type;
    }
    /* `val xs: [UInt8] = [1, 2]`: integer (and float) literal elements take
     * the list's element type, as they do for `[T; N]`, `[T; <=N]` and
     * `xs.push(1)` (#676). */
    if (decl_type->kind == IRON_TYPE_ARRAY && !decl_type->array.is_bounded &&
        decl_type->array.size < 0 && decl_type->array.elem &&
        init_type->kind == IRON_TYPE_ARRAY && init_type->array.elem &&
        init_type->array.size < 0 && !init_type->array.is_bounded &&
        !types_assignable(decl_type, init_type)) {
        Iron_ArrayLit *dal = (Iron_ArrayLit *)init;
        Iron_Type *delem = decl_type->array.elem;
        bool narrowed = false;
        for (int i = 0; i < dal->element_count; i++) {
            Iron_Node *e = dal->elements[i];
            Iron_Type *et = e ? ((Iron_ExprNode *)e)->resolved_type : NULL;
            long long cv;
            if (!et || et->kind == IRON_TYPE_ERROR) return init_type;
            if (is_int_literal_narrowing(delem, et, e)) narrowed = true;
            else if (et->kind == IRON_TYPE_INT && is_integer_kind(delem) &&
                     try_get_constant_int(e, &cv)) narrowed = true;  /* out of range */
            else if (!types_assignable(delem, et)) return init_type;
        }
        if (!narrowed) return init_type;
        if (!array_lit_elems_fit(ctx, delem, dal))
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        dal->resolved_type = decl_type;
        return decl_type;
    }
    if (decl_type->kind != IRON_TYPE_ARRAY || !decl_type->array.is_bounded)
        return init_type;
    if (init_type->kind != IRON_TYPE_ARRAY) return init_type;
    Iron_ArrayLit *al = (Iron_ArrayLit *)init;
    Iron_Type *elem = decl_type->array.elem;
    for (int i = 0; i < al->element_count; i++) {
        Iron_Node *e = al->elements[i];
        Iron_Type *et = e ? ((Iron_ExprNode *)e)->resolved_type : NULL;
        if (!et || !elem || et->kind == IRON_TYPE_ERROR) continue;
        if (is_int_literal_narrowing(elem, et, e)) {
            ((Iron_ExprNode *)e)->resolved_type = elem;
        } else if (!types_assignable(elem, et)) {
            return init_type;   /* reported as a mismatch by the caller */
        }
    }
    if (al->element_count > decl_type->array.size) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "%d elements do not fit in a bounded vector of at most %d",
                 al->element_count, decl_type->array.size);
        emit_error(ctx, IRON_ERR_VEC_STRICT_LENGTH_MISMATCH, init->span, msg,
                   "remove elements or raise the bound");
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    al->resolved_type = decl_type;
    return decl_type;
}

/* Visibility: a declaration without `pub` is private to the file that
 * declares it.  Reports E0320 and returns true when the use is written in
 * another user file.  Stdlib declarations are exempt, and nothing is
 * enforced when the declaring file's origin is unknown.
 *
 * `in_body`: the use is an expression of the function or method being
 * checked, or was cloned from the body of a reflection loop in it.  It is
 * then written in the file of that function: the nodes of a reflection
 * loop's expansion carry the span of the reflected field, which may be
 * declared in another file (#1539).  A type annotation that was not
 * cloned is resolved wherever its type is needed, so its own span says
 * where it is written. */
static bool report_private_use(TypeCtx *ctx, Iron_Span decl_span, Iron_Span use_span,
                               bool in_body, const char *what) {
    const char *use_file = in_body && ctx->body_file ? ctx->body_file : use_span.filename;
    if (!decl_span.filename || !use_file) return false;
    if (strcmp(decl_span.filename, use_file) == 0) return false;
    /* A library stub is a file of another package, not of the standard
     * library: what it declares without `pub` is private to the library,
     * a top-level declaration (#1430), an `init` (#1611), a method (#1614)
     * and a field (#1615) alike. */
    if (iron_stdlib_origin_classify(decl_span.filename) != 0 &&
        !iron_origin_is_library_stub(decl_span.filename))
        return false;
    if (iron_stdlib_origin_classify(use_file) != 0) return false;
    /* Report a use in the expansion of a reflection loop at the function
     * that holds the loop, not at the reflected field. */
    bool expanded = use_file == ctx->body_file &&
                    (!use_span.filename || strcmp(use_span.filename, use_file) != 0);
    char msg[512];
    snprintf(msg, sizeof(msg), "%s is private to %s and not visible from %s%s",
             what, decl_span.filename, use_file,
             expanded ? ": a reflection loop of this function uses it" : "");
    emit_error(ctx, IRON_ERR_CROSS_MODULE_PRIVATE, expanded ? ctx->body_span : use_span, msg,
               "mark it `pub` to use it from other files");
    return true;
}

/* A member without `pub`. A default body copied into an implementor is
 * exempt: it reaches the members of the implementor's own file. */
static bool report_private_member(TypeCtx *ctx, bool is_pub, Iron_Span decl_span,
                                  Iron_Span use_span, bool in_body, const char *what) {
    if (is_pub || ctx->in_iface_default) return false;
    return report_private_use(ctx, decl_span, use_span, in_body, what);
}

/* Whether the `pub` fields of an object are read and set in place, not
 * through their accessors: an object of a library stub that is not an
 * instance of a generic one. Its accessors are in the library's archive,
 * where a call of one cannot be inlined, and they do what the access does
 * (#1615). The instances of a generic object of a stub have accessors of
 * their own, made with the instance. */
static bool pub_fields_in_place(const Iron_ObjectDecl *od) {
    return od && od->generic_param_count == 0 && od->name &&
           iron_origin_is_library_stub(od->span.filename) &&
           !iron_generics_instance_of(od->name, NULL, NULL);
}

/* A field the standard library keeps to itself (stdlib_private.h): E0320
 * when the use is outside the library. */
static bool report_library_private_field(TypeCtx *ctx, Iron_ObjectDecl *od, Iron_Field *f,
                                         Iron_Span use_span, bool construction) {
    if (!od || !od->name || !f || !f->name) return false;
    /* A program's own type of the same name is E0201 already. */
    if (type_name_declared_twice(ctx, od->name)) return false;
    if (!iron_stdlib_private_field(od->name, f->name)) return false;
    int start = ctx->program ? ctx->program->user_source_start_line : 0;
    if (!iron_stdlib_private_in_library(od->span, start) ||
        iron_stdlib_private_in_library(ctx->body_file ? ctx->body_span : use_span, start))
        return false;
    /* An access expanded from a reflection loop (`x.(f)`) carries the
     * field's own span: report it where the program can act on it. */
    bool expanded = ctx->body_file && iron_stdlib_private_in_library(use_span, start);
    if (expanded) use_span = ctx->body_span;
    char msg[512];
    snprintf(msg, sizeof(msg), "field '%s' of '%s'%s is private to the standard library%s",
             f->name, od->name, construction ? " (set by its field-wise constructor)" : "",
             expanded ? ": a reflection loop of this function uses it" : "");
    emit_error(ctx, IRON_ERR_CROSS_MODULE_PRIVATE, use_span, msg,
               construction
                   ? "the library makes values of this type: use its documented functions"
                   : "the field is the library's own state: use the methods of the type");
    return true;
}

/* An interface without `pub` is private to the file that declares it, as
 * every other top-level declaration (#842). An interface is named in type
 * annotations, `impl` lists and generic bounds, which the resolver's check
 * of identifiers in expressions does not see. */
static void report_private_interface(TypeCtx *ctx, Iron_Symbol *sym, Iron_Span use_span,
                                     bool in_reflection_body) {
    if (!sym || sym->sym_kind != IRON_SYM_INTERFACE || sym->is_pub || !sym->name) return;
    if (ctx->private_iface_file && use_span.filename &&
        use_span.line == ctx->private_iface_line &&
        use_span.col == ctx->private_iface_col &&
        strcmp(ctx->private_iface_file, use_span.filename) == 0)
        return;
    char what[256];
    snprintf(what, sizeof(what), "interface '%s'", sym->name);
    if (report_private_member(ctx, false, sym->span, use_span, in_reflection_body, what)) {
        ctx->private_iface_file = use_span.filename;
        ctx->private_iface_line = use_span.line;
        ctx->private_iface_col  = use_span.col;
    }
}

/* An enum without `pub` is private to the file that declares it, and its
 * variants with it. An enum is named by a construction (`E.V`, `E.V(x)`)
 * or a match arm (`E.V`, `E.V(x)`, `V(x)`, `V`), none of which is an
 * identifier the resolver checks, and for an unqualified arm only the
 * subject says which enum is meant (#1593, #1705). Judged by the file of
 * the function being checked, so a reflection loop and an interface
 * default count as written where they are written; an interface default
 * is not exempt here, as it is for members. A private enum of a library
 * stub is private to the library (#1430). */
static void report_private_enum(TypeCtx *ctx, Iron_EnumDecl *ed, Iron_Span use_span) {
    if (!ed || ed->is_pub || !ed->name) return;
    char what[256];
    snprintf(what, sizeof(what), "enum '%s'", ed->name);
    report_private_use(ctx, ed->span, use_span, true, what);
}

/* A name in a type position that names no type, enum or interface: a
 * type annotation, an `impl` list or a generic bound (#1536). */
static void report_unknown_type(TypeCtx *ctx, const char *name, Iron_Span span) {
    char msg[256];
    snprintf(msg, sizeof(msg), "unknown type '%s'", name);
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg, NULL);
}

/* A method that implements an interface method is as visible as the
 * interface: callers reach it through the interface anyway. */
static bool method_implements_interface(TypeCtx *ctx, const char *type_name,
                                        const char *method_name) {
    if (!type_name || !method_name || !ctx->global_scope) return false;
    Iron_Symbol *tsym = iron_scope_lookup(ctx->global_scope, type_name);
    if (!tsym || !tsym->decl_node || tsym->decl_node->kind != IRON_NODE_OBJECT_DECL)
        return false;
    Iron_ObjectDecl *od = (Iron_ObjectDecl *)tsym->decl_node;
    for (int j = 0; j < od->implements_count; j++) {
        Iron_Symbol *isym = od->implements_names[j]
            ? iron_scope_lookup(ctx->global_scope, od->implements_names[j]) : NULL;
        if (!isym || !isym->decl_node ||
            isym->decl_node->kind != IRON_NODE_INTERFACE_DECL) continue;
        Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)isym->decl_node;
        for (int k = 0; k < iface->method_count; k++) {
            Iron_Node *sn = iface->method_sigs[k];
            if (sn && sn->kind == IRON_NODE_FUNC_DECL &&
                ((Iron_FuncDecl *)sn)->name &&
                strcmp(((Iron_FuncDecl *)sn)->name, method_name) == 0)
                return true;
        }
    }
    return false;
}

/* An object without an init is constructed field by field, which writes
 * every field; from another file that needs every field to be `pub`. */
static void report_private_field_construction(TypeCtx *ctx, Iron_ObjectDecl *od,
                                              Iron_Span use_span) {
    if (!od) return;
    if (iron_stdlib_private_object(od->name)) {
        for (int i = 0; i < od->field_count; i++)
            if (report_library_private_field(ctx, od, (Iron_Field *)od->fields[i],
                                             use_span, true))
                return;
    }
    if (!od->is_pub) return;  /* a private object is reported by name */
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f || f->is_pub) continue;
        char what[256];
        snprintf(what, sizeof(what), "field '%s' of '%s' (set by its field-wise constructor)",
                 f->name ? f->name : "?", od->name ? od->name : "?");
        if (report_private_member(ctx, false, od->span, use_span, true, what)) return;
    }
}

static void emit_warning(TypeCtx *ctx, int code, Iron_Span span,
                         const char *msg, const char *suggestion) {
    const char *pm = iron_generics_prettify(msg, ctx->arena);
    if (pm) msg = pm;
    const char *ps = suggestion ? iron_generics_prettify(suggestion, ctx->arena) : NULL;
    if (ps) suggestion = ps;
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (typecheck.c:emit_warning msg) */ msg_copy = "analyzer error"; }
    const char *sug_copy = NULL;
    if (suggestion) {
        sug_copy = iron_arena_strdup(ctx->arena, suggestion, strlen(suggestion));
        if (!sug_copy) { /* HARD-09 REPLACE (typecheck.c:emit_warning suggestion) */ sug_copy = NULL; }
    }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_WARNING, code, span,
                   msg_copy, sug_copy);
}

/* Phase 22 READ-04: a readonly method calling an I/O stdlib module method
 * (Log.info, IO.write_file, Net.connect, Raylib.draw_text, ...). Fires when
 * the enclosing method is readonly (not pure: Pitfall 1 guard) and the
 * receiver is a known I/O module identifier. Depends only on the receiver's
 * name, so it also runs when the receiver did not type-check (no stdlib
 * loaded). */
static void check_readonly_io_call(TypeCtx *ctx, Iron_MethodCallExpr *mc) {
    if (ctx->in_readonly_method && !ctx->in_pure_method &&
        mc->object && mc->object->kind == IRON_NODE_IDENT) {
        Iron_Ident *recv_id_ro = (Iron_Ident *)mc->object;
        if (recv_id_ro->name) {
            static const char *const IRON_RO_IO_MODULES[] = {
                "IO", "Log", "Net", "Raylib",
            };
            for (size_t i = 0;
                 i < sizeof(IRON_RO_IO_MODULES) /
                     sizeof(IRON_RO_IO_MODULES[0]);
                 i++) {
                if (strcmp(recv_id_ro->name, IRON_RO_IO_MODULES[i]) == 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot call I/O method '%s.%s' in readonly method",
                             recv_id_ro->name,
                             mc->method ? mc->method : "?");
                    emit_error(ctx, IRON_ERR_READONLY_IO, mc->span, msg,
                               "a readonly method cannot do I/O: drop `readonly` from it, or do the I/O in the caller");
                    break;
                }
            }
        }
    }
}

/* ── Phase 85 INIT helpers ──────────────────────────────────────────────────
 *
 * iron_find_init_by_name walks program->decls looking for a MethodDecl that
 * is an init (is_init=true) on the given type. init_name==NULL finds the
 * anonymous init (init_name==NULL on MethodDecl); a non-NULL init_name
 * finds a named init whose init_name matches. Returns NULL if no match.
 *
 * Callers:
 *   - IRON_NODE_CONSTRUCT handler: dispatch `Type(args)` to the anonymous
 *     init when one exists (Plan 85-02 Task 2 PART A).
 *   - IRON_NODE_METHOD_CALL handler: dispatch `Type.name(args)` to the named
 *     init (Plan 85-02 Task 2 PART B) AND detect `self.<named>` delegation
 *     inside init bodies (Plan 85-02 Task 1 E0251).
 */
static Iron_MethodDecl *iron_find_init_by_name(TypeCtx *ctx,
                                                const char *type_name,
                                                const char *init_name) {
    if (!ctx->program || !type_name) return NULL;
    int n = 0;
    Iron_MethodDecl **inits = iron_method_index_inits(tc_methods(ctx), type_name, &n);
    for (int i = 0; i < n; i++) {
        Iron_MethodDecl *md = inits[i];
        if (init_name == NULL) {
            if (md->init_name == NULL) return md;
        } else {
            if (md->init_name && strcmp(md->init_name, init_name) == 0) return md;
        }
    }
    return NULL;
}

/* Clone an InitUnassignedEntry stb_ds string-set. Allocates a fresh map,
 * copies every key from src (value sentinel = 1). Caller owns the result
 * and must shfree it. */
static void init_unassigned_clone(InitUnassignedEntry **out,
                                  InitUnassignedEntry  *src) {
    *out = NULL;
    sh_new_strdup(*out);
    if (!src) return;
    for (ptrdiff_t i = 0; i < shlen(src); i++) {
        shput(*out, src[i].key, 1);
    }
}

static int type_bit_width(const Iron_Type *t) {
    if (!t) return 0;
    switch ((int)(t->kind)) {
        case IRON_TYPE_INT8:   case IRON_TYPE_UINT8:   return 8;
        case IRON_TYPE_INT16:  case IRON_TYPE_UINT16:  return 16;
        case IRON_TYPE_INT32:  case IRON_TYPE_UINT32:  return 32;
        case IRON_TYPE_INT64:  case IRON_TYPE_UINT64:  return 64;
        case IRON_TYPE_INT:    case IRON_TYPE_UINT:    return 64;
        case IRON_TYPE_FLOAT32:                        return 32;
        case IRON_TYPE_FLOAT64: case IRON_TYPE_FLOAT:  return 64;
        case IRON_TYPE_BOOL:                           return 1;
        /* -Wswitch-enum opt-out: predicate is numeric-only; non-numeric kinds
         * return 0 meaning "no defined bit width". */
        default:                                       return 0;
    }
}

static bool value_fits_type(int64_t val, const Iron_Type *t) {
    if (!t) return false;
    switch ((int)(t->kind)) {
        case IRON_TYPE_INT8:   return val >= -128 && val <= 127;
        case IRON_TYPE_INT16:  return val >= -32768 && val <= 32767;
        case IRON_TYPE_INT32:  return val >= INT32_MIN && val <= INT32_MAX;
        case IRON_TYPE_INT64:  return true;
        case IRON_TYPE_INT:    return true;
        case IRON_TYPE_UINT8:  return val >= 0 && val <= 255;
        case IRON_TYPE_UINT16: return val >= 0 && val <= 65535;
        case IRON_TYPE_UINT32: return val >= 0 && (uint64_t)val <= UINT32_MAX;
        case IRON_TYPE_UINT64: return val >= 0;
        case IRON_TYPE_UINT:   return val >= 0;
        /* -Wswitch-enum opt-out: non-integer kinds are never passed an int
         * literal to check; the predicate defaults to "fits" so non-int
         * contexts don't emit spurious overflow diagnostics. */
        default:               return true;
    }
}

static bool is_narrow_integer(const Iron_Type *t) {
    if (!t) return false;
    switch ((int)(t->kind)) {
        case IRON_TYPE_INT8:  case IRON_TYPE_INT16:  case IRON_TYPE_INT32:
        case IRON_TYPE_UINT8: case IRON_TYPE_UINT16: case IRON_TYPE_UINT32:
            return true;
        /* -Wswitch-enum opt-out: predicate is strictly for sub-word integer
         * kinds; every other Iron_TypeKind is non-narrow. */
        default:
            return false;
    }
}

static bool is_compound_assign_op(Iron_OpKind op) {
    return op == IRON_TOK_PLUS_ASSIGN  ||
           op == IRON_TOK_MINUS_ASSIGN ||
           op == IRON_TOK_STAR_ASSIGN  ||
           op == IRON_TOK_SLASH_ASSIGN ||
           op == IRON_TOK_SHL_ASSIGN   ||
           op == IRON_TOK_SHR_ASSIGN   ||
           op == IRON_TOK_AMP_ASSIGN   ||
           op == IRON_TOK_PIPE_ASSIGN  ||
           op == IRON_TOK_CARET_ASSIGN;
}

/* Opaque pointers carry addresses. A pointee access needs a concrete type. */
static bool reject_opaque_access(TypeCtx *ctx, const Iron_Type *type, Iron_Span span) {
    if (!iron_type_is_void_pointer(type)) return false;
    emit_error(ctx, IRON_ERR_OPAQUE_POINTER, span, "cannot access storage through *unchecked Void",
               "cast to a pointer to the concrete type with Ptr.cast[T](p)");
    return true;
}

static bool is_stringifiable(TypeCtx *ctx, const Iron_Type *t) {
    if (!t) return false;
    if (iron_type_is_numeric(t)) return true;
    if (t->kind == IRON_TYPE_BOOL) return true;
    if (t->kind == IRON_TYPE_STRING) return true;
    if (t->kind == IRON_TYPE_ENUM) return true;
    /* T? of a primitive or String prints "null" or the value. */
    if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner) {
        const Iron_Type *in = t->nullable.inner;
        if (iron_type_is_numeric(in) || in->kind == IRON_TYPE_BOOL || in->kind == IRON_TYPE_STRING ||
            in->kind == IRON_TYPE_ENUM)
            return true;
    }
    /* Phase 33 STDLIB-10 (Plan 33-06): *unchecked T
     * with a primitive pointee is stringifiable — emit_c interpolates as the
     * dereferenced value. Matches the new interp-string formatter arm in
     * emit_c.c IRON_LIR_INTERP_STRING. Structured pointees still trigger
     * W0602 (no to_string contract for bare pointer to struct). */
    /* A checked pointer to a scalar prints its pointee too, through a
     * generation checked load (hir_lower wraps the part in a deref). */
    if (t->kind == IRON_TYPE_PTR && t->ptr.pointee) {
        const Iron_Type *p = t->ptr.pointee;
        if (iron_type_is_numeric(p) || p->kind == IRON_TYPE_BOOL ||
            (!t->ptr.is_unchecked && p->kind == IRON_TYPE_STRING)) return true;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && ctx->program) {
        const char *tname = t->object.decl->name;
        if (iron_method_index_find(tc_methods(ctx), tname, "to_string", NULL)) return true;
    }
    return false;
}

/* How to turn a value of type `got` into the `expected` one, when there is a
 * usual way: a null check, a numeric conversion, interpolation, parsing,
 * upgrading a weak reference. NULL when there is nothing specific to say. */
static const char *conversion_hint(TypeCtx *ctx, Iron_Type *expected, Iron_Type *got) {
    if (!expected || !got || expected->kind == IRON_TYPE_ERROR || got->kind == IRON_TYPE_ERROR)
        return NULL;
    char buf[320];
    /* [Named] vs [Dog]: the hint is about the elements. */
    bool elements = false;
    while (expected->kind == IRON_TYPE_ARRAY && got->kind == IRON_TYPE_ARRAY &&
           expected->array.elem && got->array.elem) {
        expected = expected->array.elem;
        got = got->array.elem;
        elements = true;
    }
    const char *es = iron_type_to_string(expected, ctx->arena);
    if (expected->kind == IRON_TYPE_INTERFACE && expected->interface.decl &&
        got->kind == IRON_TYPE_OBJECT && got->object.decl && got->object.decl->name) {
        const char *in = expected->interface.decl->name ? expected->interface.decl->name : es;
        snprintf(buf, sizeof(buf),
                 "object '%s' does not declare `impl %s`: write `object %s impl %s { ... }` "
                 "and define its methods",
                 got->object.decl->name, in, got->object.decl->name, in);
    } else if (got->kind == IRON_TYPE_NULLABLE && got->nullable.inner &&
        expected->kind != IRON_TYPE_NULLABLE && types_assignable(expected, got->nullable.inner)) {
        snprintf(buf, sizeof(buf),
                 "the value may be null: check it first (`if x != null { ... }` makes it '%s' "
                 "inside), or use get_or(key, default) for a map", es);
    } else if (got->kind == IRON_TYPE_VOID) {
        snprintf(buf, sizeof(buf), "the expression produces no value (Void)");
    } else if (is_prelude_result(got) != is_prelude_result(expected)) {
        /* `val n: Int = s.to_int()`, `s.to_int() + 1`: the operation can
         * fail, and its Result is not the value. */
        snprintf(buf, sizeof(buf),
                 "a Result is the value or an error: `match` on it, or use "
                 "value_or(default) or expect(message)");
    } else if (iron_type_is_numeric(expected) && iron_type_is_numeric(got)) {
        snprintf(buf, sizeof(buf), "convert it explicitly: %s(x)%s", es,
                 iron_type_is_integer(expected) && !iron_type_is_integer(got)
                     ? " (truncates toward zero)" : "");
    } else if (expected->kind == IRON_TYPE_STRING &&
               (iron_type_is_numeric(got) || got->kind == IRON_TYPE_BOOL)) {
        snprintf(buf, sizeof(buf), "make text of it with interpolation, \"{x}\", or x.to_string()");
    } else if (got->kind == IRON_TYPE_STRING && iron_type_is_integer(expected)) {
        snprintf(buf, sizeof(buf), "parse the text: s.to_int() gives a Result, s.to_int_or(default) a number");
    } else if (got->kind == IRON_TYPE_STRING && iron_type_is_numeric(expected)) {
        snprintf(buf, sizeof(buf), "parse the text: s.to_float() gives a Result, s.to_float_or(default) a number");
    } else if (got->kind == IRON_TYPE_WEAK_RC && expected->kind == IRON_TYPE_RC) {
        snprintf(buf, sizeof(buf),
                 "call w.shared() first to obtain a shared handle or null");
    } else if (!elements && expected->kind == IRON_TYPE_NULLABLE && expected->nullable.inner &&
               (iron_type_is_numeric(got) || got->kind == IRON_TYPE_STRING) &&
               iron_type_equals(expected->nullable.inner, got)) {
        /* `at + 1` where `at` is the Int? of index_of: a plain value is
         * accepted wherever its optional is expected, so this mismatch is
         * an operator whose other operand was not checked. */
        snprintf(buf, sizeof(buf),
                 "the other operand may be null: check it first (`if x != null { ... }` makes it '%s' inside)",
                 iron_type_to_string(got, ctx->arena));
    } else {
        return NULL;
    }
    return iron_arena_strdup(ctx->arena, buf, strlen(buf));
}

static void emit_type_mismatch(TypeCtx *ctx, Iron_Span span,
                                Iron_Type *expected, Iron_Type *got) {
    /* A tuple with an element that failed to check: reported there. */
    if (got && got->kind == IRON_TYPE_TUPLE)
        for (int i = 0; i < got->tuple.elem_count; i++)
            if (got->tuple.elem_types[i] && got->tuple.elem_types[i]->kind == IRON_TYPE_ERROR)
                return;
    char msg[512];
    const char *exp_s = expected ? iron_type_to_string(expected, ctx->arena) : "unknown";
    const char *got_s = got      ? iron_type_to_string(got, ctx->arena)      : "unknown";
    snprintf(msg, sizeof(msg),
             "type mismatch: expected '%s', got '%s'", exp_s, got_s);
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg,
               conversion_hint(ctx, expected, got));
}

/* Phase 4 Plan 04-01 (EDIT-07): narrow emit_type_mismatch for a literal RHS.
 *
 * When the init_node is an Iron_IntLit / Iron_FloatLit / Iron_BoolLit /
 * Iron_StringLit AND the expected type admits a simple retyping of that
 * literal, emit IRON_ERR_TYPE_MISMATCH_LITERAL (code 235) with a
 * retyped-literal .suggestion. Otherwise, fall back to the general
 * type-mismatch form. */
static void emit_type_mismatch_maybe_literal(TypeCtx *ctx, Iron_Span span,
                                              Iron_Type *expected,
                                              Iron_Type *got,
                                              Iron_Node *init_node) {
    const char *suggestion = NULL;
    bool is_literal_rhs = false;

    if (init_node && expected) {
        if (init_node->kind == IRON_NODE_INT_LIT) {
            Iron_IntLit *il = (Iron_IntLit *)init_node;
            is_literal_rhs = true;
            /* Int literal expected to be Float: "N" -> "N.0". */
            if (expected->kind == IRON_TYPE_FLOAT ||
                expected->kind == IRON_TYPE_FLOAT32 ||
                expected->kind == IRON_TYPE_FLOAT64) {
                if (il->value) {
                    size_t n = strlen(il->value) + 3; /* ".0" + NUL */
                    char *buf = (char *)iron_arena_alloc(ctx->arena, n, 1);
                    if (buf) {
                        snprintf(buf, n, "%s.0", il->value);
                        suggestion = buf;
                    }
                }
            }
        } else if (init_node->kind == IRON_NODE_FLOAT_LIT) {
            is_literal_rhs = true;
            Iron_FloatLit *fl = (Iron_FloatLit *)init_node;
            /* Float literal expected to be Int: truncate at '.'. */
            if (expected->kind == IRON_TYPE_INT ||
                expected->kind == IRON_TYPE_INT32 ||
                expected->kind == IRON_TYPE_INT64) {
                if (fl->value) {
                    const char *dot = strchr(fl->value, '.');
                    size_t head = dot ? (size_t)(dot - fl->value) : strlen(fl->value);
                    if (head == 0) head = 1; /* "0" as a fallback */
                    char *buf = (char *)iron_arena_alloc(ctx->arena, head + 1, 1);
                    if (buf) {
                        memcpy(buf, fl->value, head);
                        buf[head] = '\0';
                        suggestion = buf;
                    }
                }
            }
        } else if (init_node->kind == IRON_NODE_BOOL_LIT ||
                   init_node->kind == IRON_NODE_STRING_LIT) {
            is_literal_rhs = true;
        }
        /* A number or Bool where a String is expected: the quoted literal.
         * A numeric string where a number is expected: the bare number. */
        if (is_literal_rhs && !suggestion && expected->kind == IRON_TYPE_STRING) {
            const char *v = NULL;
            if (init_node->kind == IRON_NODE_INT_LIT) v = ((Iron_IntLit *)init_node)->value;
            else if (init_node->kind == IRON_NODE_FLOAT_LIT) v = ((Iron_FloatLit *)init_node)->value;
            else if (init_node->kind == IRON_NODE_BOOL_LIT)
                v = ((Iron_BoolLit *)init_node)->value ? "true" : "false";
            if (v) {
                size_t n = strlen(v) + 3;
                char *buf = (char *)iron_arena_alloc(ctx->arena, n, 1);
                if (buf) { snprintf(buf, n, "\"%s\"", v); suggestion = buf; }
            }
        } else if (is_literal_rhs && !suggestion && init_node->kind == IRON_NODE_STRING_LIT &&
                   iron_type_is_numeric(expected)) {
            const char *v = ((Iron_StringLit *)init_node)->value;
            bool numeric = v && v[0];
            bool dot = false;
            for (const char *c = v; numeric && *c; c++) {
                if (*c == '.' && !dot && !iron_type_is_integer(expected)) dot = true;
                else if (!(*c >= '0' && *c <= '9') && !(c == v && *c == '-')) numeric = false;
            }
            if (numeric) suggestion = iron_arena_strdup(ctx->arena, v, strlen(v));
        }
    }

    if (!is_literal_rhs) {
        /* Not a literal — use the existing general form (code 202). */
        emit_type_mismatch(ctx, span, expected, got);
        return;
    }

    /* Literal RHS: emit code 235 with message that still shows the general
     * "type mismatch: expected 'X', got 'Y'" phrasing so message parity
     * holds. If suggestion remains NULL, fall back to the bare expected-
     * type printed form so .suggestion is never NULL for a 235 emit. */
    char msg[512];
    const char *exp_s = expected ? iron_type_to_string(expected, ctx->arena) : "unknown";
    const char *got_s = got      ? iron_type_to_string(got, ctx->arena)      : "unknown";
    snprintf(msg, sizeof(msg),
             "type mismatch: expected '%s', got '%s'", exp_s, got_s);
    if (!suggestion) {
        /* No literal to offer: say how to convert. (A bare type name used
         * to stand here, and the LSP offered to replace the literal with
         * it; the quickfix now only takes a literal.) */
        suggestion = conversion_hint(ctx, expected, got);
    }
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH_LITERAL, span, msg, suggestion);
}

/* Implicit coercion rules for assignment compatibility.
 *
 * Currently only widening is implicit:
 * - Int32 -> Int: always safe, no data loss.
 *
 * Narrowing (Int -> Int32) is NOT implicit -- it requires either:
 *   (a) An integer literal (checked separately at each assignment site), or
 *   (b) An explicit Int32() cast expression.
 * Per user decision: "Narrowing requires explicit cast."
 */
static bool types_assignable(const Iron_Type *decl_t, const Iron_Type *init_t) {
    if (!decl_t || !init_t) return true;
    /* Phase 23 VEC: [T;<=N] and [T;N] are disjoint types — reject cross-assignment.
     * Caller specializes the diagnostic to E0283 when this returns false on
     * matching elem + matching size + differing is_bounded. */
    if (decl_t->kind == IRON_TYPE_ARRAY && init_t->kind == IRON_TYPE_ARRAY &&
        decl_t->array.size >= 0 && init_t->array.size >= 0 &&
        decl_t->array.is_bounded != init_t->array.is_bounded &&
        iron_type_equals(decl_t->array.elem, init_t->array.elem)) {
        return false;
    }
    /* A plain list accepts any storage alignment. Its descriptor retains
     * the actual alignment when borrowed by a mutable parameter. */
    if (decl_t->kind == IRON_TYPE_ARRAY && init_t->kind == IRON_TYPE_ARRAY &&
        decl_t->array.size < 0 && init_t->array.size < 0 &&
        (decl_t->array.storage_align || init_t->array.storage_align))
        return (!decl_t->array.storage_align ||
                 decl_t->array.storage_align == init_t->array.storage_align) &&
               iron_type_equals(decl_t->array.elem, init_t->array.elem);
    if (decl_t->kind == IRON_TYPE_FUNC && init_t->kind == IRON_TYPE_FUNC &&
        decl_t->func.is_threadsafe != init_t->func.is_threadsafe) {
        Iron_Type shape = *init_t;
        shape.func.is_threadsafe = decl_t->func.is_threadsafe;
        if (iron_type_equals(decl_t, &shape)) return true;
    }
    if (iron_type_equals(decl_t, init_t)) return true;
    /* No implicit numeric conversion, Int32 -> Int included (manual 2):
     * `a *= b` with a: Int and b: Int32 built while `b *= a` did not. */

    /* Phase 20 PTR-13 (nullable accept): a `null` literal is assignable to
     * any nullable type `T?`. Required so `val p: ?*Point = null` analyzes
     * cleanly while `val p: *Point = null` still triggers the dedicated
     * IRON_ERR_PTR_NULL_DEREF path at the val/var binding site. This rule
     * also makes `val q: Int? = null` work at last; pre-Phase-20 the path
     * silently fell through to E0202 because no NULL -> NULLABLE rule
     * existed. */
    if (decl_t->kind == IRON_TYPE_NULLABLE && init_t->kind == IRON_TYPE_NULL) {
        return true;
    }
    /* A T value is a T? (lowering wraps it with has_value = true). */
    if (decl_t->kind == IRON_TYPE_NULLABLE && decl_t->nullable.inner &&
        init_t->kind != IRON_TYPE_NULLABLE &&
        types_assignable(decl_t->nullable.inner, init_t)) {
        return true;
    }

    /* Phase 27 POL-08 (Plan 27-02): `weak rc T` is implicitly nullable.
     * `var w: weak rc T = weak rc null` lowers to an assignment from
     * IRON_TYPE_WEAK_RC(NULL sentinel) into IRON_TYPE_WEAK_RC(T) — accept
     * regardless of inner-type match because the runtime carries a literal
     * NULL pointer in either case. Also accept bare `null` so
     * `var w: weak rc T = null` works (desugars to weak rc null per GA3). */
    if (decl_t->kind == IRON_TYPE_WEAK_RC &&
        init_t->kind == IRON_TYPE_WEAK_RC &&
        init_t->weak_rc.inner &&
        init_t->weak_rc.inner->kind == IRON_TYPE_NULL) {
        return true;
    }
    if (decl_t->kind == IRON_TYPE_WEAK_RC && init_t->kind == IRON_TYPE_NULL) {
        return true;
    }

    /* Checked and unchecked pointers have different representations. */
    if (decl_t->kind == IRON_TYPE_PTR && init_t->kind == IRON_TYPE_PTR) {
        return iron_type_equals(decl_t, init_t);
    }

    /* Cross-kind PTR <-> non-PTR is never assignable. NULL-literal
     * compatibility is handled separately (decl_t may be IRON_TYPE_NULLABLE
     * wrapping IRON_TYPE_PTR for `?*T`). */
    if (decl_t->kind == IRON_TYPE_PTR && init_t->kind != IRON_TYPE_PTR) return false;
    if (decl_t->kind != IRON_TYPE_PTR && init_t->kind == IRON_TYPE_PTR) return false;
    /* Interface assignment: a concrete object type is assignable to an interface
     * type when the object declares `impl` for that interface. */
    if (decl_t->kind == IRON_TYPE_INTERFACE && init_t->kind == IRON_TYPE_OBJECT) {
        Iron_ObjectDecl *obj = init_t->object.decl;
        Iron_InterfaceDecl *iface = decl_t->interface.decl;
        if (obj && iface) {
            for (int i = 0; i < obj->implements_count; i++) {
                if (strcmp(obj->implements_names[i], iface->name) == 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* A signature type kept from an earlier round of generic instantiation
 * that could not be resolved then (`-> Cell[T]` of a generic method whose
 * Cell instance did not exist yet): the call was typed with it in the
 * final round and emitted as `int`. */
typedef struct {
    const Iron_Type *seen[64];
    int count;
} StaleSeen;

static bool stale_type_rec(const Iron_Type *t, int depth, StaleSeen *seen) {
    if (!t) return true;
    if (depth > 16) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_ERROR:    return true;
        case IRON_TYPE_ARRAY:    return stale_type_rec(t->array.elem, depth + 1, seen);
        case IRON_TYPE_NULLABLE: return stale_type_rec(t->nullable.inner, depth + 1, seen);
        case IRON_TYPE_RC:       return stale_type_rec(t->rc.inner, depth + 1, seen);
        case IRON_TYPE_WEAK_RC:  return stale_type_rec(t->weak_rc.inner, depth + 1, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (stale_type_rec(t->tuple.elem_types[i], depth + 1, seen)) return true;
            return false;
        case IRON_TYPE_FUNC:
            for (int i = 0; t->func.param_types && i < t->func.param_count; i++)
                if (stale_type_rec(t->func.param_types[i], depth + 1, seen)) return true;
            return t->func.return_type && stale_type_rec(t->func.return_type, depth + 1, seen);
        case IRON_TYPE_OBJECT:
            /* Map / Set element types */
            return (t->object.elem && stale_type_rec(t->object.elem, depth + 1, seen)) ||
                   (t->object.elem2 && stale_type_rec(t->object.elem2, depth + 1, seen));
        case IRON_TYPE_ENUM: {
            for (int i = 0; t->enu.type_args && i < t->enu.type_arg_count; i++)
                if (stale_type_rec(t->enu.type_args[i], depth + 1, seen)) return true;
            /* Each round's resolver makes new enum types and fills their
             * payload types; an enum type kept from an earlier round holds
             * the payloads as they resolved then. A payload naming a
             * generic instance that did not exist yet (`shared [Int]`, a
             * `Box[String]`) is an ERROR there, and the drop and copy glue
             * of every holder of the enum skipped it. */
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int i = 0; i < seen->count; i++)
                if (seen->seen[i] == t) return false;
            if (seen->count < (int)(sizeof(seen->seen) / sizeof(seen->seen[0])))
                seen->seen[seen->count++] = t;
            const Iron_EnumDecl *ed = t->enu.decl;
            for (int v = 0; v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (stale_type_rec(t->enu.variant_payload_types[v][k], depth + 1, seen))
                        return true;
            }
            return false;
        }
        default:                 return false;
    }
}

static bool stale_signature_type(const Iron_Type *t, int depth) {
    StaleSeen seen;
    seen.count = 0;
    return stale_type_rec(t, depth, &seen);
}

/* Context-directed generic enum completion:
 * When `val r: Result[Int, String] = Result.Ok(100)`, only T=Int can be
 * inferred from the construct; E cannot be inferred from Ok's payload.
 * If the declared type is a fully-instantiated monomorphized enum with the
 * same base decl, copy its type_args into the construct's resolved_type so
 * the types match without a spurious type-mismatch error.
 * This does NOT validate that the inferred args are compatible — that is
 * enforced by the construct's own argument type-check above. */
/* Once a generic enum construct has its type (`Opt.Some(x)` completed to
 * Opt[Opt[Int]] by an annotation), a payload that is itself a construct
 * with open type arguments (`Opt.None` there) takes the payload type: it
 * was left an `Opt[unknown]` and emitted C that did not compile. */
static void fill_open_payload_constructs(Iron_Node *node, Iron_Type *et, int depth) {
    if (!node || node->kind != IRON_NODE_ENUM_CONSTRUCT || !et || depth > 16 ||
        et->kind != IRON_TYPE_ENUM || !et->enu.decl || !et->enu.variant_payload_types)
        return;
    Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
    Iron_EnumDecl *ed = et->enu.decl;
    int vi = -1;
    for (int j = 0; j < ed->variant_count; j++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
        if (ev && ev->name && ec->variant_name && strcmp(ev->name, ec->variant_name) == 0) {
            vi = j;
            break;
        }
    }
    if (vi < 0 || !et->enu.variant_payload_types[vi]) return;
    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];
    for (int k = 0; k < ec->arg_count && k < ev->payload_count; k++) {
        Iron_Node *a = ec->args[k];
        Iron_Type *pt = et->enu.variant_payload_types[vi][k];
        if (!a || a->kind != IRON_NODE_ENUM_CONSTRUCT || !pt || pt->kind != IRON_TYPE_ENUM)
            continue;
        Iron_EnumConstruct *ac = (Iron_EnumConstruct *)a;
        Iron_Type *at = ac->resolved_type;
        if (at && at->kind == IRON_TYPE_ENUM && at->enu.decl == pt->enu.decl &&
            !iron_type_equals(at, pt) &&
            (!at->enu.type_args ||
             (at->enu.mangled_name && strstr(at->enu.mangled_name, "_unknown")))) {
            ac->resolved_type = pt;
        }
        fill_open_payload_constructs(a, ac->resolved_type, depth + 1);
    }
}

static void maybe_fill_missing_generic_args(Iron_Node *init_node,
                                             Iron_Type *decl_type) {
    if (!init_node || !decl_type) return;
    if (decl_type->kind != IRON_TYPE_ENUM) return;
    if (!decl_type->enu.mangled_name) return;  /* decl_type not a monomorphized generic */
    if (init_node->kind != IRON_NODE_ENUM_CONSTRUCT) return;
    Iron_EnumConstruct *ec = (Iron_EnumConstruct *)init_node;
    if (!ec->resolved_type) return;
    if (ec->resolved_type->kind != IRON_TYPE_ENUM) return;
    if (ec->resolved_type->enu.decl != decl_type->enu.decl) return;  /* different base enum */
    /* Both are instantiations of the same generic enum.
     * Replace ec->resolved_type with decl_type to fill in any missing args. */
    ec->resolved_type = decl_type;
    fill_open_payload_constructs(init_node, decl_type, 0);
}

static bool try_get_constant_int(Iron_Node *node, long long *out);

/* Allow integer literals to implicitly narrow to any narrow integer type
 * when the literal value fits in the target range.
 * `val x: UInt8 = 255` is safe because 255 fits in UInt8.
 * `val x: UInt8 = someIntVar` is NOT allowed -- use UInt8(someIntVar).
 * A bare INT_LIT or `-INT_LIT` counts as a literal for this check.
 */
static bool is_integer_kind(const Iron_Type *t) {
    if (!t) return false;
    switch ((int)(t->kind)) {
        case IRON_TYPE_INT:   case IRON_TYPE_INT8:   case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:  case IRON_TYPE_UINT8:  case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
            return true;
        /* -Wswitch-enum opt-out: every other kind is not an integer. */
        default:
            return false;
    }
}

/* A FLOAT_LIT or -FLOAT_LIT. */
static bool is_constant_float_literal(const Iron_Node *node) {
    if (!node) return false;
    if (node->kind == IRON_NODE_FLOAT_LIT) return true;
    if (node->kind == IRON_NODE_UNARY) {
        const Iron_UnaryExpr *ue = (const Iron_UnaryExpr *)node;
        return ue->op == IRON_TOK_MINUS && ue->operand &&
               ue->operand->kind == IRON_NODE_FLOAT_LIT;
    }
    return false;
}

/* A numeric literal takes the numeric type its context requires: an integer
 * literal (INT_LIT or -INT_LIT) becomes any integer type whose range holds
 * its value; a float literal becomes Float32 / Float64.  Callers retype the
 * literal node to decl_t when this returns true.  Integer and float
 * literals never cross over.
 * `val x: UInt8 = 255` is fine; `val x: UInt8 = someIntVar` is NOT -- use
 * UInt8(someIntVar). */
static bool is_int_literal_narrowing(const Iron_Type *decl_t, const Iron_Type *init_t,
                                     const Iron_Node *init_node) {
    if (!decl_t || !init_t || !init_node) return false;
    if (init_t->kind == IRON_TYPE_FLOAT) {
        return (decl_t->kind == IRON_TYPE_FLOAT32 ||
                decl_t->kind == IRON_TYPE_FLOAT64) &&
               is_constant_float_literal(init_node);
    }
    if (init_t->kind != IRON_TYPE_INT) return false;
    if (!is_integer_kind(decl_t) || decl_t->kind == IRON_TYPE_INT) return false;
    if (init_node->kind == IRON_NODE_INT_LIT && ((const Iron_IntLit *)init_node)->exceeds_int)
        return decl_t->kind == IRON_TYPE_UINT64 || decl_t->kind == IRON_TYPE_UINT;
    long long val;
    if (!try_get_constant_int((Iron_Node *)init_node, &val)) {
        unsigned long long uval;
        return (decl_t->kind == IRON_TYPE_UINT64 || decl_t->kind == IRON_TYPE_UINT) &&
               fold_constant_u64(init_node, &uval, 0);
    }
    return value_fits_type(val, decl_t);
}

/* Range text for an integer type, e.g. "-128..127". */
static const char *integer_range_text(const Iron_Type *t) {
    switch ((int)(t ? t->kind : IRON_TYPE_ERROR)) {
        case IRON_TYPE_INT8:   return "-128..127";
        case IRON_TYPE_INT16:  return "-32768..32767";
        case IRON_TYPE_INT32:  return "-2147483648..2147483647";
        case IRON_TYPE_UINT8:  return "0..255";
        case IRON_TYPE_UINT16: return "0..65535";
        case IRON_TYPE_UINT32: return "0..4294967295";
        case IRON_TYPE_UINT:
        case IRON_TYPE_UINT64: return "0..18446744073709551615";
        /* -Wswitch-enum opt-out: Int / Int64 hold every literal value. */
        default:               return NULL;
    }
}

/* An integer literal whose context wants an integer type that cannot hold
 * it: report "literal 300 does not fit in Int8 (-128..127)" and return true
 * so the caller skips its generic type-mismatch error. */
static bool literal_range_error(TypeCtx *ctx, const Iron_Type *decl_t,
                                const Iron_Type *init_t, Iron_Node *init_node) {
    if (!decl_t || !init_t || !init_node) return false;
    if (init_t->kind != IRON_TYPE_INT || !is_integer_kind(decl_t)) return false;
    if (init_node->kind == IRON_NODE_INT_LIT && ((Iron_IntLit *)init_node)->exceeds_int &&
        decl_t->kind != IRON_TYPE_UINT64 && decl_t->kind != IRON_TYPE_UINT) {
        const char *range = integer_range_text(decl_t);
        char msg[256];
        snprintf(msg, sizeof(msg), "literal %s does not fit in %s%s%s%s",
                 ((Iron_IntLit *)init_node)->value,
                 iron_type_to_string((Iron_Type *)decl_t, ctx->arena),
                 range ? " (" : "", range ? range : "", range ? ")" : "");
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH_LITERAL, init_node->span, msg,
                   "use a value within the type's range or a wider type");
        ((Iron_IntLit *)init_node)->exceeds_int = false;   /* reported */
        return true;
    }
    long long val;
    if (!try_get_constant_int(init_node, &val)) return false;
    if (value_fits_type(val, decl_t)) return false;
    const char *range = integer_range_text(decl_t);
    char msg[256];
    snprintf(msg, sizeof(msg), "%s %lld does not fit in %s%s%s%s",
             init_node->kind == IRON_NODE_INT_LIT ||
             (init_node->kind == IRON_NODE_UNARY &&
              ((Iron_UnaryExpr *)init_node)->op == (Iron_OpKind)IRON_TOK_MINUS &&
              ((Iron_UnaryExpr *)init_node)->operand &&
              ((Iron_UnaryExpr *)init_node)->operand->kind == IRON_NODE_INT_LIT)
                 ? "literal" : "constant expression", val,
             iron_type_to_string((Iron_Type *)decl_t, ctx->arena),
             range ? " (" : "", range ? range : "", range ? ")" : "");
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH_LITERAL, init_node->span, msg,
               "use a value within the type's range or a wider type");
    return true;
}

/* The elements of a literal that initializes an array of `elem`: a literal
 * element takes `elem` (int literal narrowing), one out of its range is
 * E0292 and any other element that is not an `elem` is E0202, each at the
 * element. Returns false when it reported an error (#677). */
static bool array_lit_elems_fit(TypeCtx *ctx, Iron_Type *elem, Iron_ArrayLit *al) {
    bool ok = true;
    for (int i = 0; elem && i < al->element_count; i++) {
        Iron_Node *e = al->elements[i];
        Iron_Type *et = e ? ((Iron_ExprNode *)e)->resolved_type : NULL;
        if (!et || et->kind == IRON_TYPE_ERROR || elem->kind == IRON_TYPE_ERROR) continue;
        if (is_int_literal_narrowing(elem, et, e)) {
            ((Iron_ExprNode *)e)->resolved_type = elem;
            continue;
        }
        if (types_assignable(elem, et)) continue;
        if (!literal_range_error(ctx, elem, et, e))
            emit_type_mismatch_maybe_literal(ctx, e->span, elem, et, e);
        ok = false;
    }
    return ok;
}

/* The value of an integer constant expression: a literal, or literals
 * combined with unary - and ~ and binary + - * / % & | ^ << >> (manual
 * 2: a constant expression behaves like the literal it folds to, #341).
 * Fails on overflow, division by zero and out-of-range shifts. */
static bool fold_constant_int(Iron_Node *node, long long *out, int depth) {
    if (!node || depth > 64) return false;
    if (node->kind == IRON_NODE_INT_LIT) {
        Iron_IntLit *lit = (Iron_IntLit *)node;
        if (!lit->value) return false;
        errno = 0;
        long long v = strtoll(lit->value, NULL, 10);
        if (errno) return false;
        *out = v;
        return true;
    }
    if (node->kind == IRON_NODE_UNARY) {
        Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
        long long v;
        if (!fold_constant_int(ue->operand, &v, depth + 1)) return false;
        if (ue->op == IRON_TOK_MINUS) {
            if (v == LLONG_MIN) return false;
            *out = -v;
            return true;
        }
        if (ue->op == IRON_TOK_TILDE) { *out = ~v; return true; }
        return false;
    }
    if (node->kind == IRON_NODE_BINARY) {
        Iron_BinaryExpr *be = (Iron_BinaryExpr *)node;
        long long a, b;
        if (!fold_constant_int(be->left, &a, depth + 1) ||
            !fold_constant_int(be->right, &b, depth + 1)) return false;
        switch ((int)be->op) {
            case IRON_TOK_PLUS:  return !__builtin_add_overflow(a, b, out);
            case IRON_TOK_MINUS: return !__builtin_sub_overflow(a, b, out);
            case IRON_TOK_STAR:  return !__builtin_mul_overflow(a, b, out);
            case IRON_TOK_SLASH:
                if (b == 0 || (a == LLONG_MIN && b == -1)) return false;
                *out = a / b;
                return true;
            case IRON_TOK_PERCENT:
                if (b == 0 || (a == LLONG_MIN && b == -1)) return false;
                *out = a % b;
                return true;
            case IRON_TOK_AMP:   *out = a & b; return true;
            case IRON_TOK_PIPE:  *out = a | b; return true;
            case IRON_TOK_CARET: *out = a ^ b; return true;
            case IRON_TOK_SHL:
                if (a < 0 || b < 0 || b > 62 || a > (LLONG_MAX >> b)) return false;
                *out = a << b;
                return true;
            case IRON_TOK_SHR:
                if (b < 0 || b > 63) return false;
                *out = a >> b;
                return true;
            /* -Wswitch-enum opt-out: comparisons and logical operators do
             * not produce an integer. */
            default:
                return false;
        }
    }
    return false;
}

static bool try_get_constant_int(Iron_Node *node, long long *out) {
    return fold_constant_int(node, out, 0);
}

bool iron_constant_int_value(Iron_Node *node, long long *out) {
    return try_get_constant_int(node, out);
}

/* The value of an integer constant expression folded as UInt64 (for a
 * constant that takes UInt64 or UInt and has a literal above the largest
 * Int, `x / (18446744073709551614 | 1)`). Fails on a negative value,
 * overflow, division by zero and out-of-range shifts. */
static bool fold_constant_u64(const Iron_Node *node, unsigned long long *out, int depth) {
    if (!node || depth > 64) return false;
    if (node->kind == IRON_NODE_INT_LIT) {
        const Iron_IntLit *lit = (const Iron_IntLit *)node;
        if (!lit->value || lit->value[0] == '-') return false;
        errno = 0;
        unsigned long long v = strtoull(lit->value, NULL, 10);
        if (errno) return false;
        *out = v;
        return true;
    }
    if (node->kind == IRON_NODE_BINARY) {
        const Iron_BinaryExpr *be = (const Iron_BinaryExpr *)node;
        unsigned long long a, b;
        if (!fold_constant_u64(be->left, &a, depth + 1) ||
            !fold_constant_u64(be->right, &b, depth + 1)) return false;
        switch ((int)be->op) {
            case IRON_TOK_PLUS:  return !__builtin_add_overflow(a, b, out);
            case IRON_TOK_MINUS: return !__builtin_sub_overflow(a, b, out);
            case IRON_TOK_STAR:  return !__builtin_mul_overflow(a, b, out);
            case IRON_TOK_SLASH:   if (b == 0) return false; *out = a / b; return true;
            case IRON_TOK_PERCENT: if (b == 0) return false; *out = a % b; return true;
            case IRON_TOK_AMP:   *out = a & b; return true;
            case IRON_TOK_PIPE:  *out = a | b; return true;
            case IRON_TOK_CARET: *out = a ^ b; return true;
            case IRON_TOK_SHL:
                if (b > 63 || (b > 0 && (a >> (64 - b)) != 0)) return false;
                *out = a << b;
                return true;
            case IRON_TOK_SHR:   if (b > 63) return false; *out = a >> b; return true;
            /* -Wswitch-enum opt-out: no other operator yields an integer. */
            default: return false;
        }
    }
    return false;
}

/* A float constant expression (float literals combined with unary `-` and
 * `+ - * /`): its value, for the range check of a conversion to an integer
 * type (E0311). */
static bool fold_constant_float(const Iron_Node *node, double *out, int depth) {
    if (!node || depth > 64) return false;
    if (node->kind == IRON_NODE_FLOAT_LIT) {
        const Iron_FloatLit *lit = (const Iron_FloatLit *)node;
        if (!lit->value) return false;
        *out = strtod(lit->value, NULL);
        return true;
    }
    if (node->kind == IRON_NODE_UNARY) {
        const Iron_UnaryExpr *ue = (const Iron_UnaryExpr *)node;
        double v;
        if (ue->op != IRON_TOK_MINUS || !fold_constant_float(ue->operand, &v, depth + 1))
            return false;
        *out = -v;
        return true;
    }
    if (node->kind == IRON_NODE_BINARY) {
        const Iron_BinaryExpr *be = (const Iron_BinaryExpr *)node;
        double a, b;
        if (!fold_constant_float(be->left, &a, depth + 1) ||
            !fold_constant_float(be->right, &b, depth + 1)) return false;
        switch ((int)be->op) {
            case IRON_TOK_PLUS:  *out = a + b; return true;
            case IRON_TOK_MINUS: *out = a - b; return true;
            case IRON_TOK_STAR:  *out = a * b; return true;
            case IRON_TOK_SLASH: *out = a / b; return true;
            default: return false;
        }
    }
    return false;
}

/* Whether the float v, truncated toward zero, is a value of the integer
 * type t (NaN and infinities are not). */
static bool float_fits_int_type(double v, const Iron_Type *t) {
    if (v != v) return false;
    double lo, hi;   /* the open interval (lo, hi) truncates into t */
    switch ((int)t->kind) {
        case IRON_TYPE_INT8:   lo = -129.0; hi = 128.0; break;
        case IRON_TYPE_INT16:  lo = -32769.0; hi = 32768.0; break;
        case IRON_TYPE_INT32:  lo = -2147483649.0; hi = 2147483648.0; break;
        case IRON_TYPE_UINT8:  lo = -1.0; hi = 256.0; break;
        case IRON_TYPE_UINT16: lo = -1.0; hi = 65536.0; break;
        case IRON_TYPE_UINT32: lo = -1.0; hi = 4294967296.0; break;
        case IRON_TYPE_UINT:
        case IRON_TYPE_UINT64: lo = -1.0; hi = 18446744073709551616.0; break;
        default:
            /* Int, Int64: -2^63 itself is a value; the next double below
             * is not */
            return v >= -9223372036854775808.0 && v < 9223372036854775808.0;
    }
    return v > lo && v < hi;
}

/* Give an integer constant expression the type its context chose, down to
 * its literals, so `a + (2 + 3)` with `a: Int8` is Int8 throughout. */
static void retype_int_constant(Iron_Node *node, Iron_Type *t, int depth) {
    if (!node || depth > 64) return;
    ((Iron_ExprNode *)node)->resolved_type = t;
    if (node->kind == IRON_NODE_UNARY) {
        retype_int_constant(((Iron_UnaryExpr *)node)->operand, t, depth + 1);
    } else if (node->kind == IRON_NODE_BINARY) {
        retype_int_constant(((Iron_BinaryExpr *)node)->left, t, depth + 1);
        retype_int_constant(((Iron_BinaryExpr *)node)->right, t, depth + 1);
    }
}

/* ── Generic constraint helpers ──────────────────────────────────────────── */

/* Whether interface type `have` satisfies constraint `want` (#1197): every
 * member of `want` is a method of `have` with the same parameters (types
 * and `var`), the same result and a tier at least as strict. A member
 * without a receiver (a static function) or one whose parameters or result
 * name the implementing type (`Self`) cannot be covered: a generic
 * instantiated with an interface type calls its members through a value,
 * which has no implementation of a static function and no single
 * implementing type. On failure `why` names the member. */
static bool iface_type_covers(TypeCtx *ctx, Iron_InterfaceDecl *have,
                              Iron_InterfaceDecl *want, char *why, size_t why_n) {
    for (int k = 0; k < want->method_count; k++) {
        Iron_Node *wn = want->method_sigs[k];
        if (!wn || wn->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *w = (Iron_FuncDecl *)wn;
        if (!w->name) continue;
        if (w->is_static) {
            snprintf(why, why_n, "'%s.%s' is a static function, which an interface type "
                     "has no implementation of", want->name, w->name);
            return false;
        }
        bool self = iron_type_ann_mentions_self(w->return_type);
        for (int i = 0; !self && i < w->param_count; i++) {
            Iron_Param *p = (Iron_Param *)w->params[i];
            self = p && p->kind == IRON_NODE_PARAM && iron_type_ann_mentions_self(p->type_ann);
        }
        if (self) {
            snprintf(why, why_n, "'%s.%s' uses Self outside its receiver, and an "
                     "interface type has no single implementing type", want->name, w->name);
            return false;
        }
        if (have == want) continue;
        Iron_FuncDecl *h = NULL;
        for (int j = 0; j < have->method_count && !h; j++) {
            Iron_Node *hn = have->method_sigs[j];
            if (hn && hn->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)hn)->name &&
                strcmp(((Iron_FuncDecl *)hn)->name, w->name) == 0)
                h = (Iron_FuncDecl *)hn;
        }
        if (!h || h->is_static) {
            snprintf(why, why_n, "'%s' has no method '%s'", have->name, w->name);
            return false;
        }
        bool same = h->param_count == w->param_count && iron_iface_sig_dispatchable(h) &&
                    !iron_type_ann_mentions_self(h->return_type);
        for (int i = 0; same && i < w->param_count; i++) {
            Iron_Param *wp = (Iron_Param *)w->params[i];
            Iron_Param *hp = (Iron_Param *)h->params[i];
            if (!wp || !hp || wp->kind != IRON_NODE_PARAM || hp->kind != IRON_NODE_PARAM) continue;
            Iron_Type *wt = resolve_type_annotation(ctx, wp->type_ann);
            Iron_Type *ht = resolve_type_annotation(ctx, hp->type_ann);
            same = wp->is_var == hp->is_var && iron_type_equals(wt, ht);
        }
        if (same) {
            Iron_Type *wr = w->return_type ? resolve_type_annotation(ctx, w->return_type)
                                           : iron_type_make_primitive(IRON_TYPE_VOID);
            Iron_Type *hr = h->return_type ? resolve_type_annotation(ctx, h->return_type)
                                           : iron_type_make_primitive(IRON_TYPE_VOID);
            same = iron_type_equals(wr, hr);
        }
        if (!same) {
            snprintf(why, why_n, "'%s.%s' does not have the parameters and result of '%s.%s'",
                     have->name, w->name, want->name, w->name);
            return false;
        }
        if ((w->is_pure && !h->is_pure) ||
            (w->is_readonly && !h->is_readonly && !h->is_pure)) {
            snprintf(why, why_n, "'%s.%s' is %s but '%s.%s' is %s", have->name, w->name,
                     h->is_pure ? "pure" : h->is_readonly ? "readonly" : "mutating",
                     want->name, w->name, w->is_pure ? "pure" : "readonly");
            return false;
        }
    }
    return true;
}

/* Check if concrete_type satisfies the named constraint.
 * A constraint is satisfied if:
 *   (a) The constraint name resolves to an interface, and the concrete type
 *       is an object that declares `impl ConstraintName` (its methods were
 *       checked against the interface at the declaration), OR
 *   (b) the concrete type is an interface type whose methods cover the
 *       constraint's (iface_type_covers): an interface type cannot declare
 *       `impl`.
 * An object conforms to an interface only by declaring `impl` (#1224):
 * methods of the same names and signatures are not enough.
 * Returns true if satisfied or if constraint cannot be resolved. */
static bool type_satisfies_constraint(TypeCtx *ctx, Iron_Type *concrete_type,
                                       const char *constraint_name, char *why, size_t why_n) {
    if (!concrete_type || !constraint_name) return true;
    if (concrete_type->kind == IRON_TYPE_ERROR) return true;
    /* A type parameter of the generic being checked (`Map[K, Int]` in the
     * signature of `func f[K: Hashable]`): every instance is checked again
     * with its concrete type argument, which is where the constraint
     * applies; rejecting K here rejected every generic Map key. */
    if (concrete_type->kind == IRON_TYPE_GENERIC_PARAM) return true;

    /* Phase 33 OQ-01 / GA1: primitive-key carve-out. The built-in hashable
     * primitives satisfy `Hashable` directly — without an explicit
     * `impl Hashable` — because the hash
     * container backing (IRON_MAP_IMPL / IRON_SET_IMPL) hashes them natively.
     * This is the "minimal built-in constraint set" decision in CONTEXT GA1;
     * it is scoped strictly to constraint_name == "Hashable" so it does NOT
     * leak into any future user-defined constraint. The set: the Int/UInt
     * sized family, Bool, and String (UTF-8 String hashes by bytes). Floats
     * are deliberately EXCLUDED (NaN/-0.0 hashing hazards). This branch runs
     * BEFORE the interface-resolution lookup so it fires even on the (now
     * rare) path where Hashable has not yet resolved as an interface. */
    if (strcmp(constraint_name, "Hashable") == 0) {
        /* if-chain (not switch) deliberately — the file is built under
         * -Werror=switch-enum, which rejects a default-covered switch over
         * Iron_TypeKind; an if-chain sidesteps the exhaustiveness demand for
         * this small allowlist. */
        Iron_TypeKind k = concrete_type->kind;
        if (k == IRON_TYPE_INT    || k == IRON_TYPE_INT8   || k == IRON_TYPE_INT16  ||
            k == IRON_TYPE_INT32  || k == IRON_TYPE_INT64  ||
            k == IRON_TYPE_UINT   || k == IRON_TYPE_UINT8  || k == IRON_TYPE_UINT16 ||
            k == IRON_TYPE_UINT32 || k == IRON_TYPE_UINT64 ||
            k == IRON_TYPE_BOOL   || k == IRON_TYPE_STRING) {
            return true;  /* built-in hashable primitive */
        }
        /* A key of interface type is hashed and compared through the
         * `Hashable` dispatchers (#1214), so only `Hashable` itself: the
         * values of another interface convert to no `Hashable` value
         * (conformance is nominal, and whether every implementor of it
         * declares `impl Hashable` is a whole-program property). */
        if (k == IRON_TYPE_INTERFACE) {
            if (concrete_type->interface.decl && concrete_type->interface.decl->name &&
                strcmp(concrete_type->interface.decl->name, "Hashable") == 0)
                return true;
            snprintf(why, why_n, "an interface type other than `Hashable` is not a key "
                     "type: '%s' converts to no `Hashable` value",
                     iron_type_to_string(concrete_type, ctx->arena));
            return false;
        }
        /* A `shared` handle is no `Hashable` value either. */
        if (k == IRON_TYPE_RC) {
            snprintf(why, why_n, "a `shared` type is not a key type");
            return false;
        }
        /* else fall through to the object satisfaction path */
    }

    /* Look up the constraint as an interface */
    Iron_Symbol *csym = iron_scope_lookup(ctx->global_scope, constraint_name);
    if (!csym || csym->sym_kind != IRON_SYM_INTERFACE) return true;

    /* PROT-03 row 10 (AUDIT-01 M-severity): csym->decl_node may be NULL for
     * builtin interfaces with no source decl; guard then assert kind before
     * casting so a wrong-kind decl_node aborts in Debug instead of silently
     * misreading memory. */
    if (!csym->decl_node) return true;
    /* HARD-10 KEEP (audit row typecheck.c:474): csym->sym_kind is filtered to
     * IRON_SYM_INTERFACE above (line 467) which is only set by the resolver
     * for IRON_NODE_INTERFACE_DECL symbols — structural invariant. */
    IRON_NODE_ASSERT_KIND(csym->decl_node, IRON_NODE_INTERFACE_DECL);
    Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)csym->decl_node;
    if (!iface) return true;

    /* An interface type satisfies it by its method set (#1197). */
    if (concrete_type->kind == IRON_TYPE_INTERFACE && concrete_type->interface.decl)
        return iface_type_covers(ctx, concrete_type->interface.decl, iface, why, why_n);

    /* Check (a): object explicitly implements the interface */
    if (concrete_type->kind == IRON_TYPE_OBJECT && concrete_type->object.decl) {
        Iron_ObjectDecl *od = concrete_type->object.decl;
        for (int i = 0; i < od->implements_count; i++) {
            if (strcmp(od->implements_names[i], constraint_name) == 0)
                return true;
        }
    }

    if (concrete_type->kind == IRON_TYPE_OBJECT && concrete_type->object.decl &&
        concrete_type->object.decl->name) {
        snprintf(why, why_n, "'%s' does not declare `impl %s`",
                 iron_type_to_string(concrete_type, ctx->arena), constraint_name);
        return false;
    }

    /* Primitives and other non-object types do not satisfy interface constraints */
    return false;
}

/* Check generic constraints for a declaration with generic params.
 * generic_params: array of Iron_Ident* nodes (from FuncDecl/ObjectDecl)
 * generic_param_count: number of generic params
 * concrete_types: array of Iron_Type* for each param
 * concrete_count: number of concrete types provided
 * span: source span for error reporting */
static Iron_Type *generic_parameter_type(Iron_Arena *arena, const Iron_Ident *param) {
    Iron_Type *type = iron_type_make_generic_param(arena, param->name, NULL);
    if (type) type->generic_param.is_threadsafe = param->constraint_name &&
                                                 strcmp(param->constraint_name, "ThreadSafe") == 0;
    return type;
}

static void check_generic_constraints(TypeCtx *ctx,
                                       Iron_Node **generic_params,
                                       int generic_param_count,
                                       Iron_Type **concrete_types,
                                       int concrete_count,
                                       Iron_Span span) {
    int check_count = generic_param_count < concrete_count
                      ? generic_param_count : concrete_count;
    for (int i = 0; i < check_count; i++) {
        if (!generic_params[i]) continue;
        /* PROT-03 row 11 (AUDIT-01 M-severity): generic_params[] is a void**
         * of Iron_Ident*; assert the kind before casting so any future drift
         * (e.g., generic-param syntax growing constraints into a richer node)
         * aborts in Debug. */
        IRON_NODE_ASSERT_KIND(generic_params[i], IRON_NODE_IDENT);
        Iron_Ident *gp = (Iron_Ident *)generic_params[i];
        if (!gp->constraint_name) continue;

        Iron_Type *concrete = concrete_types[i];
        if (strcmp(gp->constraint_name, "ThreadSafe") == 0) {
            Iron_ThreadPart part;
            if (iron_thread_unsafe_type(concrete, false, true, &part)) {
                char why[320], msg[640];
                iron_describe_thread_part(ctx->arena, &part, why, sizeof(why));
                snprintf(msg, sizeof(msg), "type argument `%s` for `%s: ThreadSafe` is not thread-safe: %s",
                         iron_type_to_string(concrete, ctx->arena), gp->name, why);
                emit_error(ctx, IRON_ERR_THREADSAFE, span, msg, NULL);
            }
            continue;
        }
        char why[320] = "";
        if (!type_satisfies_constraint(ctx, concrete, gp->constraint_name, why, sizeof(why))) {
            char msg[768];
            const char *type_str = concrete
                ? iron_type_to_string(concrete, ctx->arena)
                : "unknown";
            snprintf(msg, sizeof(msg),
                     "type '%s' does not satisfy constraint '%s'%s%s",
                     type_str, gp->constraint_name, why[0] ? ": " : "", why);
            /* An object conforms only by declaring `impl` (#1224). */
            char help[512];
            const char *hint = NULL;
            if (concrete && concrete->kind == IRON_TYPE_OBJECT && concrete->object.decl &&
                !object_implements(concrete->object.decl, gp->constraint_name)) {
                Iron_Node *tmpl = NULL;
                const char *oname = concrete->object.decl->name;
                if (oname && (tmpl = iron_generics_instance_of(oname, NULL, NULL)) &&
                    tmpl->kind == IRON_NODE_OBJECT_DECL)
                    oname = ((Iron_ObjectDecl *)tmpl)->name;
                snprintf(help, sizeof(help),
                         "add `impl %s` to object '%s' (`object %s impl %s { ... }`) "
                         "and define its methods",
                         gp->constraint_name, oname ? oname : type_str,
                         oname ? oname : type_str, gp->constraint_name);
                hint = help;
            } else if (concrete && concrete->kind == IRON_TYPE_INTERFACE &&
                       strcmp(gp->constraint_name, "Hashable") == 0) {
                hint = "use `Hashable` as the key type, or a type that declares `impl Hashable`";
            }
            emit_error(ctx, IRON_ERR_GENERIC_CONSTRAINT, span, msg, hint);
        }
    }
}

/* ── Narrowing map helpers ────────────────────────────────────────────────── */

static Iron_Type *narrowing_get(TypeCtx *ctx, const char *name) {
    int idx = shgeti(ctx->narrowed, name);
    if (idx < 0) return NULL;
    return ctx->narrowed[idx].value;
}

static void narrowing_set(TypeCtx *ctx, const char *name, Iron_Type *ty) {
    shput(ctx->narrowed, name, ty);
}

static int narrowing_mark(TypeCtx *ctx) {
    return (int)arrlen(ctx->narrow_kills);
}

/* An assignment may have made `name` null: it is no longer narrowed, here
 * or after the enclosing blocks and branches (see narrow_kills). */
static void narrowing_kill(TypeCtx *ctx, const char *name) {
    if (!name) return;
    (void)shdel(ctx->narrowed, name);
    arrput(ctx->narrow_kills, iron_arena_strdup(ctx->arena, name, strlen(name)));
}

/* After restoring a saved map: end again what was killed since `mark`. */
static void narrowing_reapply_kills(TypeCtx *ctx, int mark) {
    for (ptrdiff_t i = mark; i < arrlen(ctx->narrow_kills); i++)
        (void)shdel(ctx->narrowed, ctx->narrow_kills[i]);
}

/* Names a statement subtree assigns (`x = ...`, including inside lambdas
 * and spawn bodies). A loop body that assigns a narrowed binding may run
 * again after the assignment, so the binding is not narrowed anywhere in
 * the body unless the loop condition narrows it afresh. */
typedef struct { const char **names; } AssignedNames;

static bool collect_assigned_visit(Iron_Visitor *v, Iron_Node *n) {
    AssignedNames *a = (AssignedNames *)v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        Iron_AssignStmt *as = (Iron_AssignStmt *)n;
        if (as->target && as->target->kind == IRON_NODE_IDENT &&
            ((Iron_Ident *)as->target)->name)
            arrput(a->names, ((Iron_Ident *)as->target)->name);
    }
    return true;
}

static void narrowing_kill_assigned_in(TypeCtx *ctx, Iron_Node *body) {
    if (!body || shlen(ctx->narrowed) == 0) return;
    AssignedNames a = { NULL };
    Iron_Visitor v = { .ctx = &a, .visit_node = collect_assigned_visit, .post_visit = NULL };
    iron_ast_walk(body, &v);
    for (ptrdiff_t i = 0; i < arrlen(a.names); i++) {
        if (shgeti(ctx->narrowed, a.names[i]) >= 0) narrowing_kill(ctx, a.names[i]);
    }
    arrfree(a.names);
}

/* Deep-copy the current narrowing map for branch analysis */
static NarrowEntry *narrowing_copy(TypeCtx *ctx) {
    NarrowEntry *copy = NULL;
    sh_new_strdup(copy);
    int n = (int)shlenu(ctx->narrowed);
    for (int i = 0; i < n; i++) {
        shput(copy, ctx->narrowed[i].key, ctx->narrowed[i].value);
    }
    return copy;
}

/* ── Generic type substitution ───────────────────────────────────────────── */

/* Recursively substitute IRON_TYPE_GENERIC_PARAM with concrete types.
 * Maps ed->generic_params[i].name -> type_args[i]. */
/* ── Type annotation resolution ─────────────────────────────────────────── */

/* `rc [T]` (#174): a shared list is `rc __RcList[T]`, a stdlib generic
 * wrapping the list in its `items` field. The instance is requested like
 * any user generic; until it is materialized (the next round) the type is
 * unresolved. */
static bool type_is_rc_list(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_RC && t->rc.inner &&
           t->rc.inner->kind == IRON_TYPE_OBJECT && t->rc.inner->object.decl &&
           t->rc.inner->object.decl->name &&
           strncmp(t->rc.inner->object.decl->name, "__RcList__", 10) == 0;
}

static Iron_Type *rc_list_type(TypeCtx *ctx, Iron_Type *elem) {
    Iron_Symbol *tmpl = iron_scope_lookup(ctx->global_scope, "__RcList");
    if (!tmpl || !tmpl->decl_node || !elem) return iron_type_make_primitive(IRON_TYPE_ERROR);
    Iron_Type *args[1] = { elem };
    const char *mangled = iron_generics_request(tmpl->decl_node, args, 1, ctx->arena);
    Iron_Symbol *isym = mangled ? iron_scope_lookup(ctx->global_scope, mangled) : NULL;
    if (!isym || !isym->type) return iron_type_make_primitive(IRON_TYPE_ERROR);
    return iron_type_make_rc(ctx->arena, isym->type);
}

/* Rewrites `*slot` (an expression of rc list type) into `(*slot).items`,
 * the list itself, so list methods, indexing and iteration apply. */
static bool rc_list_unwrap_expr(TypeCtx *ctx, Iron_Node **slot) {
    Iron_Node *e = slot ? *slot : NULL;
    if (!e || (e->kind != IRON_NODE_IDENT && e->kind != IRON_NODE_FIELD_ACCESS &&
               e->kind != IRON_NODE_INDEX && e->kind != IRON_NODE_CALL &&
               e->kind != IRON_NODE_METHOD_CALL))
        return false;
    Iron_Type *t = check_expr(ctx, e);
    if (!type_is_rc_list(t)) return false;
    Iron_FieldAccess *fa = ARENA_ALLOC(ctx->arena, Iron_FieldAccess);
    if (!fa) iron_oom_abort("typecheck.c:rc_list_unwrap_expr");
    memset(fa, 0, sizeof(*fa));
    fa->span = e->span;
    fa->kind = IRON_NODE_FIELD_ACCESS;
    fa->object = e;
    fa->field = "items";
    *slot = (Iron_Node *)fa;
    return true;
}

/* `Shape.Empty`: testing against a unit variant compares tags only, so it
 * works whatever the other variants carry. */
static bool is_unit_variant(const Iron_Node *n) {
    return n && n->kind == IRON_NODE_ENUM_CONSTRUCT &&
           ((const Iron_EnumConstruct *)n)->arg_count == 0;
}

/* The part of t that has no `==`, or NULL when values of t compare.
 * An operand of `==` compares when it is a number, a Bool, a String, an
 * enum whose payloads compare, a pointer, a shared or weak handle, a
 * nullable pointer or handle, or a tuple whose elements compare as tuple
 * elements. Inside a tuple (tuple_elem) the emitter compares an element
 * with C `==` unless it is a String, so only numbers, Bool, String, enums
 * without payloads, unchecked pointers and shared or weak handles compare
 * there. Every other kind (objects, lists, views, function and interface
 * values, ...) has no `==`. A generic parameter compares here: the body is
 * checked again for each instance. */
static const Iron_Type *type_unequatable_part(const Iron_Type *t, bool tuple_elem,
                                              int depth) {
    if (!t || depth > 16) return NULL;
    if (iron_type_is_numeric(t)) return NULL;
    switch ((int)t->kind) {
        case IRON_TYPE_ERROR:
        case IRON_TYPE_GENERIC_PARAM:
        case IRON_TYPE_BOOL:
        case IRON_TYPE_STRING:
            return NULL;
        case IRON_TYPE_ENUM:
            if (tuple_elem)
                return (t->enu.decl && t->enu.decl->has_payloads) ? t : NULL;
            return iron_type_enum_has_equality(t) ? NULL : t;
        case IRON_TYPE_PTR:
            /* #1667, undecided: whether a tuple holding a checked *T compares
             * waits for the owner; until then it is rejected (its C did not
             * compile). */
            if (tuple_elem && !t->ptr.is_unchecked) return t;
            return NULL;
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC:
            return NULL;
        case IRON_TYPE_NULLABLE: {
            const Iron_Type *in = t->nullable.inner;
            if (tuple_elem || !in) return t;
            return (in->kind == IRON_TYPE_PTR || in->kind == IRON_TYPE_RC ||
                    in->kind == IRON_TYPE_WEAK_RC) ? NULL : t;
        }
        case IRON_TYPE_TUPLE:
            if (tuple_elem) return t;
            for (int i = 0; i < t->tuple.elem_count; i++) {
                const Iron_Type *bad =
                    type_unequatable_part(t->tuple.elem_types[i], true, depth + 1);
                if (bad) return bad;
            }
            return NULL;
        case IRON_TYPE_NULL:
        case IRON_TYPE_VOID:
        case IRON_TYPE_SIMD:
            /* null is handled by the caller, Void is E0388 and SIMD
             * operands have their own check before this one. */
            return tuple_elem ? t : NULL;
        default:
            return t;
    }
}

/* The N of `[T; N]` / `[T; <=N]`: an integer literal, or the name of a
 * global `val` whose initializer is one (a `comptime` result has been
 * folded to a literal by then). Anything else was taken for "no size" and
 * the annotation silently became a growable list; it is now an error. */
/* The value of an integer constant written as a size: a literal or
 * constant expression, or a `comptime` expression evaluated now, before
 * the comptime pass (#504). */
static bool size_constant(TypeCtx *ctx, Iron_Node *n, long long *out) {
    if (!n) return false;
    if (try_get_constant_int(n, out)) return true;
    if (n->kind == IRON_NODE_COMPTIME) {
        int64_t v;
        if (iron_comptime_eval_int_const(ctx->program, ctx->global_scope, ctx->arena,
                                         ((Iron_ComptimeExpr *)n)->inner, &v)) {
            *out = (long long)v;
            return true;
        }
    }
    return false;
}

static int array_size_value(TypeCtx *ctx, Iron_Node *n) {
    long long v = -1;
    bool found = size_constant(ctx, n, &v);
    if (!found && n->kind == IRON_NODE_IDENT) {
        /* The name of a global val holding one (a comptime result too). */
        Iron_Ident *id = (Iron_Ident *)n;
        Iron_Symbol *sym = id->name ? iron_scope_lookup(ctx->global_scope, id->name) : NULL;
        if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_VAL_DECL) {
            Iron_ValDecl *vd = (Iron_ValDecl *)sym->decl_node;
            found = size_constant(ctx, vd->init, &v);
        }
    }
    if (found) {
        if (v >= 0 && v <= 0x7fffffff) return (int)v;
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, n->span,
                   "the size of a fixed array or bounded vector must be between 0 and 2147483647",
                   NULL);
        return -1;
    }
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, n->span,
               "the size of a fixed array or bounded vector must be an integer constant",
               "write a literal or the name of a global val holding one (comptime results count)");
    return -1;
}

static void set_list_attributes(TypeCtx *ctx, Iron_Type *type, const Iron_TypeAnnotation *ann) {
    type->array.layout_hint = ann->layout_hint;
    type->array.is_unordered = ann->is_unordered;
    type->array.storage_align = ann->storage_align;
    if (ann->storage_align && ann->storage_align != IRON_ALIGN_CACHELINE &&
        ann->storage_align < iron_natural_alignment(type->array.elem))
        emit_error(ctx, IRON_ERR_ALIGN_VALUE, ann->span,
                   "list storage alignment is below its element's natural alignment", NULL);
}

static bool task_representation_name(const char *name) {
    return name && (strcmp(name, "IronTaskHandle") == 0 ||
                    strcmp(name, "IronTaskTicket") == 0);
}

static bool reject_task_representation(TypeCtx *ctx, const char *name, Iron_Span span) {
    if (!task_representation_name(name) || iron_stdlib_origin_is_stub_file(span.filename))
        return false;
    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span,
               "task handles can only be created by spawn",
               "use Task[T] in declarations and move a handle with take()");
    return true;
}

static bool is_task_handle(const Iron_Type *type) {
    return type && type->kind == IRON_TYPE_OBJECT && type->object.decl &&
           strcmp(type->object.decl->name, "IronTaskHandle") == 0;
}

static Iron_Type *task_type(TypeCtx *ctx, Iron_Type *result) {
    Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, "IronTaskHandle");
    /* Analyzer-only callers can omit the standard library. */
    Iron_ObjectDecl *decl = sym && sym->type && sym->type->kind == IRON_TYPE_OBJECT
                                ? sym->type->object.decl : NULL;
    if (!decl) {
        static Iron_ObjectDecl bare_task = { .kind = IRON_NODE_OBJECT_DECL,
                                             .name = "IronTaskHandle", .is_nocopy = true };
        decl = &bare_task;
    }
    Iron_Type *type = iron_type_make_object(ctx->arena, decl);
    if (!type) return iron_type_make_primitive(IRON_TYPE_ERROR);
    type->object.elem = result ? result : iron_type_make_primitive(IRON_TYPE_INT);
    return type;
}

/* The index of the type parameter of `ed` that `ann` names and nothing
 * more (`T`, not `T?`, `[T]` or `Opt[T]`), or -1. */
static int enum_param_named(const Iron_EnumDecl *ed, const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION) return -1;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)n;
    if (!a->name || a->is_array || a->is_nullable || a->is_func || a->is_tuple ||
        a->is_pointer || a->is_rc || a->is_weak_rc || a->array_elem_ann ||
        a->generic_arg_count != 0)
        return -1;
    for (int gi = 0; gi < ed->generic_param_count; gi++) {
        const Iron_Ident *gp = (const Iron_Ident *)ed->generic_params[gi];
        if (gp && gp->kind == IRON_NODE_IDENT && gp->name && strcmp(gp->name, a->name) == 0)
            return gi;
    }
    return -1;
}

/* Does annotation `n` mention the type parameter `name` anywhere? */
static bool annotation_mentions(const Iron_Node *n, const char *name, int depth) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION || depth > 24) return false;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)n;
    if (a->name && strcmp(a->name, name) == 0 && !a->is_func && !a->is_tuple) return true;
    for (int i = 0; i < a->generic_arg_count; i++)
        if (annotation_mentions(a->generic_args[i], name, depth + 1)) return true;
    for (int i = 0; i < a->func_param_count; i++)
        if (annotation_mentions(a->func_params[i], name, depth + 1)) return true;
    for (int i = 0; i < a->tuple_elem_count; i++)
        if (annotation_mentions(a->tuple_elems[i], name, depth + 1)) return true;
    return annotation_mentions(a->func_return, name, depth + 1) ||
           annotation_mentions(a->pointer_pointee, name, depth + 1) ||
           annotation_mentions(a->weak_rc_inner, name, depth + 1) ||
           annotation_mentions(a->rc_inner, name, depth + 1) ||
           annotation_mentions(a->array_elem_ann, name, depth + 1);
}

/* May the type parameter `gi` of enum `ed` be Void? Only when every
 * variant that uses it has it as its whole payload (`Ok(T)`): that variant
 * then carries nothing and is built as `Ok()`. A use such as `Pair(T, Int)`,
 * `Many([T])` or `Maybe(T?)` would put Void where a value is held. */
static bool enum_param_may_be_void(const Iron_EnumDecl *ed, int gi) {
    const Iron_Ident *gp = (const Iron_Ident *)ed->generic_params[gi];
    if (!gp || gp->kind != IRON_NODE_IDENT || !gp->name) return false;
    for (int v = 0; v < ed->variant_count; v++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
        if (!ev) continue;
        for (int k = 0; k < ev->payload_count; k++) {
            if (!annotation_mentions(ev->payload_type_anns[k], gp->name, 0)) continue;
            if (ev->payload_count != 1 || enum_param_named(ed, ev->payload_type_anns[k]) != gi)
                return false;
        }
    }
    return true;
}

/* A type parameter of a generic function, method or object bound to Void
 * by inference (`apply(f)` for `func apply[U](g: func() -> U)`, `g(r)` for
 * `func g[T](r: Res[T, Int])` and a Res[Void, Int]): its instance would
 * have Void parameters, locals or fields. Only an enum takes Void. */
static bool reject_void_binding(TypeCtx *ctx, Iron_Type **bind, int n, Iron_Span span) {
    for (int i = 0; i < n; i++) {
        if (bind[i] && (bind[i]->kind == IRON_TYPE_VOID || has_void_position(bind[i], 0))) {
            report_void(ctx, span, VOID_HELP_GENERIC);
            return true;
        }
    }
    return false;
}

/* Did an argument fail to check (reported already)? */
static bool any_arg_failed(Iron_Node **args, int n) {
    for (int i = 0; args && i < n; i++) {
        Iron_Type *t = args[i] ? ((Iron_ExprNode *)args[i])->resolved_type : NULL;
        if (t && t->kind == IRON_TYPE_ERROR) return true;
    }
    return false;
}

/* Is `n` the annotation `Void` and nothing more? */
static bool annotation_is_bare_void(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION) return false;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)n;
    return a->name && strcmp(a->name, "Void") == 0 && !a->is_array && !a->is_nullable &&
           !a->is_func && !a->is_tuple && !a->is_pointer && !a->is_rc && !a->is_weak_rc &&
           !a->array_elem_ann && a->generic_arg_count == 0;
}

static Iron_Type *resolve_type_annotation(TypeCtx *ctx, Iron_Node *ann_node) {
    bool void_arg_ok = ctx->void_arg_ok;
    ctx->void_arg_ok = false;
    if (!ann_node) return iron_type_make_primitive(IRON_TYPE_VOID);
    /* HARD-05: cancel poll at type-annotation walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) {
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    if (ann_node->kind != IRON_NODE_TYPE_ANNOTATION) {
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    Iron_TypeAnnotation *ann = (Iron_TypeAnnotation *)ann_node;

    if (ann->reflected_field) {
        emit_error(ctx, IRON_ERR_REFLECTION_CONTEXT, ann->span,
                   "reflected field type is only valid during compile-time field expansion",
                   "use f.type inside `comptime for f in fields(T)`");
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    /* Phase 27 POL-08 (Plan 27-02): lower `weak rc T` to IRON_TYPE_WEAK_RC.
     * Placement: BEFORE the pointer arm so `weak rc T` annotations never
     * dispatch through the pointer-lowering path. */
    if (ann->is_weak_rc) {
        Iron_Type *inner_t = ann->weak_rc_inner
            ? resolve_type_annotation(ctx, ann->weak_rc_inner)
            : iron_type_make_primitive(IRON_TYPE_ERROR);
        if (!inner_t) inner_t = iron_type_make_primitive(IRON_TYPE_ERROR);
        Iron_Type *wt = iron_type_make_weak_rc(ctx->arena, inner_t);
        return wt ? wt : iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    if (ann->is_array && ann->array_elem_ann) {
        Iron_Type *elem = resolve_type_annotation(ctx, ann->array_elem_ann);
        if (!elem || elem->kind == IRON_TYPE_ERROR)
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        if (type_is_tuple_elem(elem)) {
            report_tuple_list(ctx, ann->span);
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        int size = -1;
        if (ann->array_size) size = array_size_value(ctx, ann->array_size);
        Iron_Type *arr = iron_type_make_array(ctx->arena, elem, size, ann->bounded);
        if (!arr) return iron_type_make_primitive(IRON_TYPE_ERROR);
        set_list_attributes(ctx, arr, ann);
        arr->array.is_bounded   = ann->bounded;
        if (ann->is_nullable) {
            Iron_Type *nb = iron_type_make_nullable(ctx->arena, arr);
            return nb ? nb : iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        return arr;
    }

    if (ann->is_rc) {
        /* `rc [T]`: the shared list wrapper (#174). */
        if (ann->rc_inner && ann->rc_inner->kind == IRON_NODE_TYPE_ANNOTATION &&
            ((Iron_TypeAnnotation *)ann->rc_inner)->is_array &&
            !((Iron_TypeAnnotation *)ann->rc_inner)->bounded) {
            Iron_Type *lt = resolve_type_annotation(ctx, ann->rc_inner);
            /* `rc [T]?` is a nullable shared list: as for any `rc T?`,
             * the `?` applies to the whole type. */
            bool nullable = lt && lt->kind == IRON_TYPE_NULLABLE && lt->nullable.inner;
            if (nullable) lt = lt->nullable.inner;
            if (lt && lt->kind == IRON_TYPE_ARRAY && lt->array.elem &&
                lt->array.elem->kind != IRON_TYPE_ERROR) {
                Iron_Type *rl = rc_list_type(ctx, lt->array.elem);
                if (nullable && rl && rl->kind != IRON_TYPE_ERROR) {
                    Iron_Type *nt = iron_type_make_nullable(ctx->arena, rl);
                    return nt ? nt : iron_type_make_primitive(IRON_TYPE_ERROR);
                }
                return rl;
            }
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        Iron_Type *inner_t = ann->rc_inner
            ? resolve_type_annotation(ctx, ann->rc_inner)
            : iron_type_make_primitive(IRON_TYPE_ERROR);
        if (!inner_t) inner_t = iron_type_make_primitive(IRON_TYPE_ERROR);
        if (inner_t->kind == IRON_TYPE_ERROR) return inner_t;
        if (inner_t->kind == IRON_TYPE_RC || inner_t->kind == IRON_TYPE_WEAK_RC ||
            inner_t->kind == IRON_TYPE_PTR) {
            /* Parameter annotations are resolved more than once; report
             * each bad annotation a single time. */
            bool seen = false;
            for (int di = 0; di < ctx->diags->count && !seen; di++) {
                const Iron_Diagnostic *d = &ctx->diags->items[di];
                seen = d->code == IRON_ERR_RC_BAD_POSITION &&
                       d->span.line == ann->span.line &&
                       d->span.col == ann->span.col &&
                       d->span.filename == ann->span.filename;
            }
            if (seen) return iron_type_make_primitive(IRON_TYPE_ERROR);
            char msg[256];
            snprintf(msg, sizeof(msg), "`shared` cannot wrap '%s'",
                     iron_type_to_string(inner_t, ctx->arena));
            iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                           IRON_ERR_RC_BAD_POSITION, ann->span, msg,
                           "`shared T` holds a shared, reference-counted T; "
                           "it is not a wrapper for handles or pointers");
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        /* `rc T?` is a nullable strong handle (what `upgrade()` returns),
         * not a handle to a nullable: the `?` applies to the whole type. */
        if (inner_t->kind == IRON_TYPE_NULLABLE && inner_t->nullable.inner) {
            Iron_Type *rt = iron_type_make_rc(ctx->arena, inner_t->nullable.inner);
            Iron_Type *nt = rt ? iron_type_make_nullable(ctx->arena, rt) : NULL;
            return nt ? nt : iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        Iron_Type *rt = iron_type_make_rc(ctx->arena, inner_t);
        return rt ? rt : iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    /* A leading question mark makes a pointer nullable. */
    if (ann->is_pointer) {
        /* `*Void`: the pointee is opaque, so the pointer is unchecked. */
        if (!ann->is_unchecked && annotation_is_bare_void(ann->pointer_pointee)) {
            report_void(ctx, ann->pointer_pointee->span, VOID_HELP_PTR);
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        ctx->void_arg_ok = ann->is_unchecked;
        Iron_Type *pointee_t = ann->pointer_pointee
            ? resolve_type_annotation(ctx, ann->pointer_pointee)
            : iron_type_make_primitive(IRON_TYPE_ERROR);
        ctx->void_arg_ok = false;
        if (!pointee_t) pointee_t = iron_type_make_primitive(IRON_TYPE_ERROR);
        Iron_Type *pt = iron_type_make_ptr(ctx->arena, pointee_t,
                                            ann->is_unchecked); /* Phase 25 PTR-02 */
        if (!pt) pt = iron_type_make_primitive(IRON_TYPE_ERROR);
        if (ann->is_nullable) {
            Iron_Type *np = iron_type_make_nullable(ctx->arena, pt);
            return np ? np : iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        return pt;
    }

    const char *name = ann->name;
    if (reject_task_representation(ctx, name, ann->span))
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    Iron_Type *base = NULL;

    /* Phase 87-02 SELF-01/02: resolve `Self` to the enclosing ObjectDecl type.
     * is_self_type is set by iron_parse_type_annotation when the identifier is
     * literally "Self". If we are inside a method body (enclosing_type_name is
     * set), look up the type in the global scope and return it. Otherwise emit
     * E0259 with the locked substring "'Self' is only valid". */
    if (ann->is_self_type) {
        if (ctx->enclosing_type_name) {
            Iron_Symbol *type_sym =
                iron_scope_lookup(ctx->global_scope, ctx->enclosing_type_name);
            if (type_sym && type_sym->type) {
                return ann->is_nullable
                    ? iron_type_make_nullable(ctx->arena, type_sym->type)
                    : type_sym->type;
            }
            /* enclosing_type_name is set but not yet registered (should not
             * happen in normal flow) — fall through to error type. */
        }
        /* Top-level or non-method context: emit E0259. */
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_SELF_OUTSIDE_CONTEXT,
                       ann_node->span,
                       "'Self' is only valid in method or interface signature "
                       "return types, not in free function or top-level contexts",
                       NULL);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    /* `[Self]` keeps the element's name on the list annotation: it names
     * the enclosing type as a bare `Self` does. */
    if (name && strcmp(name, "Self") == 0 && ctx->enclosing_type_name)
        name = ctx->enclosing_type_name;

    /* Phase 59 01d: tuple-type annotation — (T0, T1, ...) */
    if (ann->is_tuple) {
        int n = ann->tuple_elem_count;
        Iron_Type **elem_types = (Iron_Type **)iron_arena_alloc(
            ctx->arena, sizeof(Iron_Type *) * (size_t)n,
            _Alignof(Iron_Type *));
        if (!elem_types) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation tuple_elems) */ return NULL; }
        for (int i = 0; i < n; i++) {
            elem_types[i] = ann->tuple_elems
                ? resolve_type_annotation(ctx, ann->tuple_elems[i])
                : iron_type_make_primitive(IRON_TYPE_ERROR);
            if (!elem_types[i]) {
                elem_types[i] = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
        }
        Iron_Type *tt = iron_type_make_tuple(ctx->arena, elem_types, n);
        /* `(A, B)?` (#1479); keep in step with hir_lower's resolve_type_ann. */
        return tt && ann->is_nullable ? iron_type_make_nullable(ctx->arena, tt) : tt;
    }

    /* Phase 33: func-type annotation — func(T, U) -> R */
    if (ann->is_func) {
        /* Resolve parameter types */
        Iron_Type **param_types = NULL;
        int param_count = ann->func_param_count;
        if (param_count > 0) {
            param_types = iron_arena_alloc(ctx->arena, sizeof(Iron_Type *) * param_count, _Alignof(Iron_Type *));
            if (!param_types) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation func_params) */ return NULL; }
            for (int i = 0; i < param_count; i++) {
                param_types[i] = resolve_type_annotation(ctx, ann->func_params[i]);
            }
        }

        /* Resolve return type (NULL means void) */
        Iron_Type *ret = ann->func_return
            ? resolve_type_annotation(ctx, ann->func_return)
            : iron_type_make_primitive(IRON_TYPE_VOID);

        base = iron_type_make_func(ctx->arena, param_types, param_count, ret);
        if (base) base->func.is_threadsafe = ann->is_threadsafe;
        /* HARD-09 CR-02: propagate NULL from OOM to IRON_TYPE_ERROR poison. */
        if (!base) base = iron_type_make_primitive(IRON_TYPE_ERROR);

        /* If this is an array-of-func, wrap in array type */
        if (ann->is_array) {
            int size = -1;
            if (ann->array_size) size = array_size_value(ctx, ann->array_size);
            Iron_Type *arr = iron_type_make_array(ctx->arena, base, size, ann->bounded);
            /* HARD-09 CR-02: NULL-propagation fallback. */
            if (!arr) arr = iron_type_make_primitive(IRON_TYPE_ERROR);
            base = arr;
            /* Phase 48: propagate layout annotations; only safe if the wrapped
             * type is IRON_TYPE_ARRAY (not the IRON_TYPE_ERROR fallback). */
            if (base && base->kind == IRON_TYPE_ARRAY) {
                set_list_attributes(ctx, base, ann);
                /* Phase 23 VEC-01: propagate bounded flag from annotation to type */
                base->array.is_bounded   = ann->bounded;
            }
        }

        if (ann->is_nullable) {
            Iron_Type *nb = iron_type_make_nullable(ctx->arena, base);
            /* HARD-09 CR-02: NULL-propagation fallback. */
            base = nb ? nb : iron_type_make_primitive(IRON_TYPE_ERROR);
        }

        return base;
    }

    /* A value or enum variant can have the same spelling as a built-in
     * alias (MysqlValue.Bytes and Bytes). Only a type declaration shadows
     * the alias when resolving a type annotation. */
    Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, name);
    if (sym && sym->sym_kind != IRON_SYM_TYPE && sym->sym_kind != IRON_SYM_ENUM &&
        sym->sym_kind != IRON_SYM_INTERFACE)
        sym = NULL;

    /* Check primitives by name */
    if      (strcmp(name, "Int")     == 0) base = iron_type_make_primitive(IRON_TYPE_INT);
    else if (strcmp(name, "Int8")    == 0) base = iron_type_make_primitive(IRON_TYPE_INT8);
    else if (strcmp(name, "Int16")   == 0) base = iron_type_make_primitive(IRON_TYPE_INT16);
    else if (strcmp(name, "Int32")   == 0) base = iron_type_make_primitive(IRON_TYPE_INT32);
    else if (strcmp(name, "Int64")   == 0) base = iron_type_make_primitive(IRON_TYPE_INT64);
    else if (strcmp(name, "UInt")    == 0) base = iron_type_make_primitive(IRON_TYPE_UINT);
    else if (strcmp(name, "UInt8")   == 0) base = iron_type_make_primitive(IRON_TYPE_UINT8);
    else if (strcmp(name, "UInt16")  == 0) base = iron_type_make_primitive(IRON_TYPE_UINT16);
    else if (strcmp(name, "UInt32")  == 0) base = iron_type_make_primitive(IRON_TYPE_UINT32);
    else if (strcmp(name, "UInt64")  == 0) base = iron_type_make_primitive(IRON_TYPE_UINT64);
    else if (strcmp(name, "Float")   == 0) base = iron_type_make_primitive(IRON_TYPE_FLOAT);
    else if (strcmp(name, "Float32") == 0) base = iron_type_make_primitive(IRON_TYPE_FLOAT32);
    else if (strcmp(name, "Float64") == 0) base = iron_type_make_primitive(IRON_TYPE_FLOAT64);
    else if (strcmp(name, "Bool")    == 0) base = iron_type_make_primitive(IRON_TYPE_BOOL);
    else if (strcmp(name, "String")  == 0) base = iron_type_make_primitive(IRON_TYPE_STRING);
    else if (strcmp(name, "Void")    == 0) {
        /* A result (`-> Void`), the pointee of `*unchecked` or a type
         * argument of an enum, and nothing else; never `Void?` or `[Void]`
         * (manual 2.1.1). The type is left as it is, so nothing else is
         * reported about the same code. */
        if ((!ann->is_result && !void_arg_ok) || ann->is_nullable || ann->is_array)
            report_void(ctx, ann->span, VOID_HELP_TYPE);
        base = iron_type_make_primitive(IRON_TYPE_VOID);
    }
    else if (!sym &&
             (!strcmp(name, "Simd") || !strcmp(name, "Mask"))) {
        if (ann->generic_arg_count == 2) {
            Iron_Type *elem = resolve_type_annotation(ctx, ann->generic_args[0]);
            /* A Void lane was reported where it is written (E0388). */
            if (elem && elem->kind == IRON_TYPE_VOID)
                return iron_type_make_primitive(IRON_TYPE_ERROR);
            const char *width = ((Iron_TypeAnnotation *)ann->generic_args[1])->name;
            char *end = NULL;
            long lanes = width ? strtol(width, &end, 10) : 0;
            if (width && end && !*end && lanes > 0 && lanes <= 128)
                base = iron_type_make_simd(ctx->arena, elem, (unsigned)lanes, !strcmp(name, "Mask"));
        }
        if (!base) {
            emit_error(ctx, IRON_ERR_SIMD_SHAPE, ann_node->span,
                       "invalid SIMD lane type or count", "use a fixed-width numeric lane and a supported power-of-two count");
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
    }
    else if (strcmp(name, "Task") == 0 &&
             (ann->generic_arg_count > 0 || !sym)) {
        if (ann->generic_arg_count != 1) {
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ann->span,
                       "Task requires one result type", "write Task[T]");
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        base = task_type(ctx, resolve_type_annotation(ctx, ann->generic_args[0]));
    }
    /* Views (manual 2.15): `Bytes` is View[UInt8]. A user type of the same
     * name wins. */
    else if ((strcmp(name, "View") == 0 || strcmp(name, "ViewMut") == 0 ||
              strcmp(name, "Bytes") == 0) &&
             !sym) {
        bool is_bytes = strcmp(name, "Bytes") == 0;
        int want = is_bytes ? 0 : 1;
        if (ann->generic_arg_count != want) {
            char msg[160];
            snprintf(msg, sizeof(msg), "'%s' takes %d type argument(s), got %d",
                     name, want, ann->generic_arg_count);
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ann_node->span, msg,
                       is_bytes ? "Bytes is View[UInt8]" : "write View[T] or ViewMut[T]");
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        Iron_Type *elem = is_bytes ? iron_type_make_primitive(IRON_TYPE_UINT8)
                                   : resolve_type_annotation(ctx, ann->generic_args[0]);
        if (!elem || elem->kind == IRON_TYPE_ERROR) return iron_type_make_primitive(IRON_TYPE_ERROR);
        base = iron_type_make_view(ctx->arena, elem, strcmp(name, "ViewMut") == 0);
        if (!base) base = iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    else {
        /* User-defined type in the global scope. */
        if (sym) {
            base = sym->type;
            if (base && base->kind == IRON_TYPE_SIMD && ann->generic_arg_count)
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ann->span, "a vector type takes no further type arguments", NULL);
            if (sym->sym_kind == IRON_SYM_INTERFACE && !sym->is_pub)
                report_private_interface(ctx, sym, ann->span, ann->in_reflection_body);
            /* Phase 33 OQ-01 (Plan 33-02): enforce generic-object constraints
             * at the TYPE-ANNOTATION site. `Map[K: Hashable, V]` /
             * `Set[T: Hashable]` are generic OBJECTs; a binding like
             * `var m: Map[NonHashable, Int]` resolves here, NOT through an
             * object-literal construction call, so the construction-site
             * check_generic_constraints calls (lines ~2624/3995/2559) never
             * fire for them. Resolve each supplied type arg and run the SAME
             * check_generic_constraints helper so the K: Hashable bound bites
             * (E0206) on bad keys. Object-literal construction keeps its own
             * checks; this is the missing annotation-site arm. */
            if (base && base->kind == IRON_TYPE_OBJECT &&
                base->object.decl &&
                base->object.decl->generic_param_count > 0 &&
                base->object.decl->generic_params &&
                ann->generic_arg_count > 0) {
                Iron_ObjectDecl *od = base->object.decl;
                int gc = od->generic_param_count < 16 ? od->generic_param_count : 16;
                Iron_Type *concrete[16];
                int ac = ann->generic_arg_count < gc ? ann->generic_arg_count : gc;
                for (int gi = 0; gi < gc; gi++) {
                    concrete[gi] = NULL;
                    if (gi < ac && ann->generic_args[gi]) {
                        concrete[gi] = resolve_type_annotation(ctx, ann->generic_args[gi]);
                    }
                }
                /* A Void argument is E0388 where it is written: not also a
                 * key that is not Hashable. */
                bool void_arg = false;
                for (int gi = 0; gi < gc; gi++)
                    if (concrete[gi] && concrete[gi]->kind == IRON_TYPE_VOID) void_arg = true;
                if (!void_arg)
                    check_generic_constraints(ctx, od->generic_params,
                                              od->generic_param_count,
                                              concrete, gc, ann_node->span);

                /* Map[K, V] / Set[T] (#193): runtime containers whose
                 * element types ride on the object type, never cloned. */
                if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
                    if (ac != gc) {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "'%s' takes %d type argument(s), got %d",
                                 od->name, gc, ann->generic_arg_count);
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ann_node->span, msg, NULL);
                        return iron_type_make_primitive(IRON_TYPE_ERROR);
                    }
                    for (int gi = 0; gi < gc; gi++)
                        if (!concrete[gi] || concrete[gi]->kind == IRON_TYPE_ERROR)
                            return iron_type_make_primitive(IRON_TYPE_ERROR);
                    Iron_Type *fresh = iron_type_make_object(ctx->arena, od);
                    if (!fresh) return iron_type_make_primitive(IRON_TYPE_ERROR);
                    fresh->object.elem = concrete[0];
                    fresh->object.elem2 = gc > 1 ? concrete[1] : NULL;
                    base = fresh;
                } else
                /* User generic object: `C[Int]` names the instance C__Int,
                 * cloned after this round (generics.c). Until it exists the
                 * annotation is unresolved; the round is redone. */
                if (ctx->program &&
                    iron_generics_is_template(tc_objects(ctx), (Iron_Node *)od)) {
                    const char *mangled = (ac == gc)
                        ? iron_generics_request((Iron_Node *)od, concrete, gc, ctx->arena)
                        : NULL;
                    Iron_Symbol *isym = mangled
                        ? iron_scope_lookup(ctx->global_scope, mangled) : NULL;
                    /* The template is in scope, but its concrete instance
                     * may have been materialized in the importing program. */
                    if (!isym && mangled && ctx->program_scope)
                        isym = iron_scope_lookup_any(ctx->program_scope, mangled);
                    if (isym && isym->type) {
                        /* `C[Int]?`: the instance, nullable (the `?` was
                         * dropped, so null was rejected and a value never
                         * wrapped). */
                        if (!ann->is_nullable) return isym->type;
                        Iron_Type *nb = iron_type_make_nullable(ctx->arena, isym->type);
                        return nb ? nb : iron_type_make_primitive(IRON_TYPE_ERROR);
                    }
                    return iron_type_make_primitive(IRON_TYPE_ERROR);
                }

                /* Phase 33 STDLIB-07/08 (Plan 33-05): the builtin generic
                 * nocopy resource surfaces carry their element on
                 * object.elem (not the enum-style monomorphization path).
                 * The constructor sets elem for Mutex/RWLock, but Channel's
                 * ctor argument (capacity) is NOT the element, so the
                 * `Channel[Int]` annotation is the only channel for the elem.
                 * Build a FRESH object type so we never mutate the shared
                 * sym->type singleton, and stash the (single) resolved arg.
                 * Phase 37 (4.3 Box completion): Box joins the list — a
                 * `Box[Sample]` annotation must carry object.elem so the
                 * receiver-form dispatch (unwrap/is_null/free) can infer the
                 * element from the annotated binding, exactly as the Box.null
                 * arm's comment promises ("the binding-site annotation is the
                 * channel that supplies the concrete element"). */
                if (od->name && ac >= 1 && concrete[0] &&
                    (strcmp(od->name, "Box") == 0 ||
                     strcmp(od->name, "Mutex") == 0 ||
                     strcmp(od->name, "MutexGuard") == 0 ||
                     strcmp(od->name, "RWLock") == 0 ||
                     strcmp(od->name, "RWReadGuard") == 0 ||
                     strcmp(od->name, "RWWriteGuard") == 0 ||
                     strcmp(od->name, "Channel") == 0)) {
                    Iron_Type *fresh = iron_type_make_object(ctx->arena, od);
                    if (fresh && fresh->kind == IRON_TYPE_OBJECT) {
                        fresh->object.elem = concrete[0];
                        base = fresh;
                    }
                }
            }
            /* Generic enum instantiation: Option[Int], Result[T, E] */
            if (base && base->kind == IRON_TYPE_ENUM &&
                base->enu.decl && base->enu.decl->generic_param_count > 0 &&
                ann->generic_arg_count > 0) {
                Iron_EnumDecl *ed = base->enu.decl;
                if (ann->generic_arg_count != ed->generic_param_count) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "generic enum '%s' expects %d type argument(s) but got %d",
                             ed->name, ed->generic_param_count, ann->generic_arg_count);
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ann_node->span, msg, NULL);
                } else {
                    /* Resolve each generic arg to a concrete type */
                    Iron_Type **type_args = iron_arena_alloc(ctx->arena,
                        sizeof(Iron_Type *) * (size_t)ann->generic_arg_count,
                        _Alignof(Iron_Type *));
                    if (!type_args) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation type_args) */ return NULL; }
                    for (int i = 0; i < ann->generic_arg_count; i++) {
                        ctx->void_arg_ok = true;
                        type_args[i] = resolve_type_annotation(ctx, ann->generic_args[i]);
                        ctx->void_arg_ok = false;
                        if (type_args[i] && type_args[i]->kind == IRON_TYPE_VOID &&
                            !enum_param_may_be_void(ed, i)) {
                            report_void(ctx, ann->generic_args[i]->span, VOID_HELP_ENUM);
                            return iron_type_make_primitive(IRON_TYPE_ERROR);
                        }
                    }

                    check_generic_constraints(ctx, ed->generic_params, ed->generic_param_count,
                                              type_args, ed->generic_param_count, ann_node->span);

                    /* Build mangled name: "Iron_Option_Int", "Iron_Result_Int_String" */
                    Iron_StrBuf sb = iron_strbuf_create(64);
                    iron_strbuf_appendf(&sb, "Iron_%s", ed->name);
                    for (int i = 0; i < ann->generic_arg_count; i++) {
                        iron_strbuf_appendf(&sb, "_%s",
                            type_mangle_component(type_args[i], ctx->arena));
                    }
                    const char *mangled = iron_arena_strdup(ctx->arena,
                        iron_strbuf_get(&sb), sb.len);
                    if (!mangled) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation mangled) */ return NULL; }
                    iron_strbuf_free(&sb);

                    /* Cycle detection / caching: if this mangled name is already being
                     * resolved (recursive generic enum like Tree[T] whose Branch variant
                     * references Tree[T] again), return the in-progress mono type to
                     * break the cycle. Also serves as a cache for repeat uses. */
                    {
                        ptrdiff_t reg_idx = shgeti(ctx->mono_registry, mangled);
                        if (reg_idx >= 0) {
                            base = ctx->mono_registry[reg_idx].value;
                            goto done_generic_mono;
                        }
                    }

                    /* Build monomorphized Iron_Type */
                    Iron_Type *mono = iron_arena_alloc(ctx->arena, sizeof(Iron_Type),
                        _Alignof(Iron_Type));
                    if (!mono) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation mono) */ return NULL; }
                    memset(mono, 0, sizeof(*mono));
                    mono->kind = IRON_TYPE_ENUM;
                    mono->enu.decl = ed;
                    mono->enu.type_args = type_args;
                    mono->enu.type_arg_count = ann->generic_arg_count;
                    mono->enu.mangled_name = mangled;

                    /* Register mono BEFORE resolving payloads to break recursive cycles
                     * (e.g. Tree[T] → Branch(Tree[T], Tree[T]) → Tree[T] again). */
                    const char *mono_key = iron_arena_strdup(ctx->arena, mangled, strlen(mangled));
                    if (!mono_key) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation mono_key) */ return NULL; }
                    shput(ctx->mono_registry, mono_key, mono);

                    /* Substitute variant_payload_types:
                     * Bind generic param names to their CONCRETE type args in a temporary
                     * scope so that recursive resolve_type_annotation calls for payloads
                     * like Tree[T] resolve directly to Tree[Int] (no post-substitution
                     * needed).  Self-referential payloads (e.g. Branch(Tree[T], Tree[T]))
                     * will find "Iron_Tree_Int" already in mono_registry and return mono,
                     * breaking the cycle without infinite recursion. */
                    Iron_Scope *saved_scope = ctx->global_scope;
                    Iron_Scope *gen_scope = iron_scope_create(ctx->arena,
                        ctx->global_scope, IRON_SCOPE_BLOCK);
                    for (int i = 0; i < ed->generic_param_count; i++) {
                        /* PROT-03 row 12 (AUDIT-01 M-severity): assert kind on
                         * the generic-param node before the Iron_Ident cast. */
                        if (ed->generic_params[i])
                            IRON_NODE_ASSERT_KIND(ed->generic_params[i], IRON_NODE_IDENT);
                        Iron_Ident *param = (Iron_Ident *)ed->generic_params[i];
                        if (param) {
                            Iron_Symbol *gsym = iron_symbol_create(ctx->arena,
                                param->name, IRON_SYM_TYPE, NULL,
                                (Iron_Span){0, 0, 0, 0, 0});
                            /* Bind the CONCRETE type arg (not a GENERIC_PARAM placeholder).
                             * This ensures Tree[T] resolves to Tree[Int] directly. */
                            gsym->type = (i < ann->generic_arg_count) ? type_args[i]
                                         : iron_type_make_generic_param(
                                               ctx->arena, param->name, NULL);
                            iron_scope_define(gen_scope, ctx->arena, gsym);
                        }
                    }
                    ctx->global_scope = gen_scope;

                    Iron_Type ***vpt = iron_arena_alloc(ctx->arena,
                        sizeof(Iron_Type **) * (size_t)ed->variant_count,
                        _Alignof(Iron_Type **));
                    if (!vpt) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation vpt) */ return NULL; }
                    memset(vpt, 0, sizeof(Iron_Type **) * (size_t)ed->variant_count);
                    for (int j = 0; j < ed->variant_count; j++) {
                        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                        if (ev->payload_count == 0) { vpt[j] = NULL; continue; }
                        Iron_Type **row = iron_arena_alloc(ctx->arena,
                            sizeof(Iron_Type *) * (size_t)ev->payload_count,
                            _Alignof(Iron_Type *));
                        if (!row) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation vpt row) */ return NULL; }
                        for (int k = 0; k < ev->payload_count; k++) {
                            /* T is already bound to the concrete type arg in gen_scope,
                             * so no post-substitution is needed. */
                            row[k] = resolve_type_annotation(
                                ctx, ev->payload_type_anns[k]);
                        }
                        vpt[j] = row;
                    }
                    ctx->global_scope = saved_scope;

                    mono->enu.variant_payload_types = vpt;

                    /* Compute payload_is_boxed for monomorphized type */
                    bool **pib = iron_arena_alloc(ctx->arena,
                        sizeof(bool *) * (size_t)ed->variant_count, _Alignof(bool *));
                    if (!pib) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation pib) */ return NULL; }
                    memset(pib, 0, sizeof(bool *) * (size_t)ed->variant_count);
                    for (int j = 0; j < ed->variant_count; j++) {
                        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                        if (ev->payload_count == 0) continue;
                        bool *pib_row = iron_arena_alloc(ctx->arena,
                            sizeof(bool) * (size_t)ev->payload_count, _Alignof(bool));
                        if (!pib_row) { /* HARD-09 REPLACE (typecheck.c:resolve_type_annotation pib row) */ return NULL; }
                        memset(pib_row, 0, sizeof(bool) * (size_t)ev->payload_count);
                        for (int k = 0; k < ev->payload_count; k++) {
                            if (vpt[j] && vpt[j][k]) {
                                pib_row[k] = iron_type_equals(vpt[j][k], mono);
                            }
                        }
                        pib[j] = pib_row;
                    }
                    mono->enu.payload_is_boxed = pib;
                    base = mono;
                    done_generic_mono:;
                }
            }
        } else {
            report_unknown_type(ctx, name, ann_node->span);
            base = iron_type_make_primitive(IRON_TYPE_ERROR);
        }
    }

    if (!base) base = iron_type_make_primitive(IRON_TYPE_ERROR);
    bool was_simd = base->kind == IRON_TYPE_SIMD;

    /* Wrap in nullable if needed (on a list annotation, `[Int]?`, the `?`
     * is the list's: the parser routes `[Int?]` through array_elem_ann) */
    if (ann->is_nullable && !ann->is_array) {
        Iron_Type *nb = iron_type_make_nullable(ctx->arena, base);
        /* HARD-09 CR-02: NULL-propagation fallback. */
        base = nb ? nb : iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    /* Wrap in array if needed */
    if (ann->is_array) {
        int size = -1;  /* dynamic by default */
        if (ann->array_size) size = array_size_value(ctx, ann->array_size);
        Iron_Type *arr = iron_type_make_array(ctx->arena, base, size, ann->bounded);
        /* HARD-09 CR-02: NULL-propagation fallback. */
        if (!arr) arr = iron_type_make_primitive(IRON_TYPE_ERROR);
        base = arr;
        /* Phase 48: propagate layout annotations; only safe if the wrapped
         * type is IRON_TYPE_ARRAY (not the IRON_TYPE_ERROR fallback). */
        if (base && base->kind == IRON_TYPE_ARRAY) {
            set_list_attributes(ctx, base, ann);
            /* Phase 23 VEC-01: propagate bounded flag from annotation to type */
            base->array.is_bounded   = ann->bounded;
        }
        if (ann->is_nullable && base && base->kind == IRON_TYPE_ARRAY) {
            Iron_Type *nb = iron_type_make_nullable(ctx->arena, base);
            base = nb ? nb : iron_type_make_primitive(IRON_TYPE_ERROR);
        }
    }

    ann->simd_type = was_simd ? base : NULL;
    return base;
}

/* ── Narrowing condition classifier ──────────────────────────────────────── */

/* Check whether `expr` is a binary comparison of `sym_name != null` or
 * `sym_name == null`. Returns: 1 for != null, -1 for == null, 0 otherwise. */
/* The narrowing key of a place: an identifier, or a field path (`p.nick`)
 * rooted at an identifier (#200). A field path narrows only when its root
 * is an immutable binding (a `val` or a read only parameter) that is not
 * an rc handle: nothing can change the field between the check and the
 * read. NULL when the place does not qualify. */
static const char *narrowing_key(TypeCtx *ctx, Iron_Node *place) {
    if (!place) return NULL;
    if (place->kind == IRON_NODE_IDENT) return ((Iron_Ident *)place)->name;
    if (place->kind != IRON_NODE_FIELD_ACCESS) return NULL;
    Iron_Node *root = place;
    int depth = 0;
    while (root && root->kind == IRON_NODE_FIELD_ACCESS && depth++ < 8)
        root = ((Iron_FieldAccess *)root)->object;
    if (!root || root->kind != IRON_NODE_IDENT) return NULL;
    Iron_Ident *rid = (Iron_Ident *)root;
    if (!rid->name) return NULL;
    Iron_Symbol *sym = tc_lookup(ctx, rid->name);
    if (!sym) sym = rid->resolved_sym;
    if (!sym || sym->is_mutable) return NULL;
    if (sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_PARAM) return NULL;
    Iron_Type *rt = sym->type;
    if (!rt || rt->kind == IRON_TYPE_RC || rt->kind == IRON_TYPE_WEAK_RC ||
        rt->kind == IRON_TYPE_PTR) return NULL;
    /* Build "root.f1.f2" from the chain. */
    const char *parts[9];
    int n = 0;
    for (Iron_Node *c = place; c && c->kind == IRON_NODE_FIELD_ACCESS && n < 8;
         c = ((Iron_FieldAccess *)c)->object)
        parts[n++] = ((Iron_FieldAccess *)c)->field;
    size_t len = strlen(rid->name) + 1;
    for (int i = 0; i < n; i++) len += (parts[i] ? strlen(parts[i]) : 0) + 1;
    char *key = (char *)iron_arena_alloc(ctx->arena, len, 1);
    if (!key) return NULL;
    size_t pos = (size_t)snprintf(key, len, "%s", rid->name);
    for (int i = n - 1; i >= 0; i--)
        pos += (size_t)snprintf(key + pos, len - pos, ".%s", parts[i] ? parts[i] : "");
    return key;
}

static int classify_null_check(TypeCtx *ctx, Iron_Node *expr, const char **out_name) {
    if (!expr || expr->kind != IRON_NODE_BINARY) return 0;
    Iron_BinaryExpr *be = (Iron_BinaryExpr *)expr;
    int is_neq = (be->op == IRON_TOK_NOT_EQUALS);
    int is_eq  = (be->op == IRON_TOK_EQUALS);
    if (!is_neq && !is_eq) return 0;

    Iron_Node *ident_side = NULL;
    if (be->right && be->right->kind == IRON_NODE_NULL_LIT) {
        ident_side = be->left;
    } else if (be->left && be->left->kind == IRON_NODE_NULL_LIT) {
        ident_side = be->right;
    }
    const char *key = narrowing_key(ctx, ident_side);
    if (!key) return 0;
    if (out_name) *out_name = key;
    return is_neq ? 1 : -1;
}

/* Phase 4 Plan 04-01 (EDIT-07): recursive "always returns" check that also
 * counts if/else with both arms terminating + match with all arms
 * terminating. This is a minimal-but-correct reachability pass for the
 * IRON_ERR_MISSING_RETURN walker below.
 *
 * Conservatively returns false for node kinds the walker doesn't understand —
 * so the walker may miss a genuine always-returns path, which is safe
 * (emits a false positive at worst; user can annotate with an explicit
 * return statement to suppress). Never returns true on ambiguous code. */
/* The `return value` statements of a spawn body, at any depth but not in a
 * nested lambda or spawn (those return for themselves), in source order. */
static void spawn_returns(Iron_Node *n, Iron_ReturnStmt ***out) {
    if (!n) return;
    if (n->kind == IRON_NODE_RETURN) {
        if (((Iron_ReturnStmt *)n)->value) arrput(*out, (Iron_ReturnStmt *)n);
    } else if (n->kind == IRON_NODE_BLOCK) {
        Iron_Block *b = (Iron_Block *)n;
        for (int i = 0; i < b->stmt_count; i++) spawn_returns(b->stmts[i], out);
    } else if (n->kind == IRON_NODE_IF) {
        Iron_IfStmt *is = (Iron_IfStmt *)n;
        spawn_returns(is->body, out);
        for (int i = 0; i < is->elif_count; i++) spawn_returns(is->elif_bodies[i], out);
        spawn_returns(is->else_body, out);
    } else if (n->kind == IRON_NODE_WHILE) {
        spawn_returns(((Iron_WhileStmt *)n)->body, out);
    } else if (n->kind == IRON_NODE_FOR && !((Iron_ForStmt *)n)->is_parallel) {
        spawn_returns(((Iron_ForStmt *)n)->body, out);
    } else if (n->kind == IRON_NODE_IN_ARENA) {
        spawn_returns(((Iron_InArenaBlock *)n)->body, out);
    } else if (n->kind == IRON_NODE_MATCH) {
        Iron_MatchStmt *ms = (Iron_MatchStmt *)n;
        for (int i = 0; i < ms->case_count; i++)
            if (ms->cases[i] && ms->cases[i]->kind == IRON_NODE_MATCH_CASE)
                spawn_returns(((Iron_MatchCase *)ms->cases[i])->body, out);
        spawn_returns(ms->else_body, out);
    }
}

static bool stmt_always_returns(Iron_Node *node) {
    if (!node) return false;
    switch ((int)node->kind) {
        case IRON_NODE_RETURN:
        case IRON_NODE_ERROR:   /* a statement that failed to parse (already reported) */
            return true;
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)node;
            if (b->stmt_count == 0) return false;
            return stmt_always_returns(b->stmts[b->stmt_count - 1]);
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            /* if-else with BOTH arms terminating always returns. */
            if (!is->else_body) return false;
            for (int i = 0; i < is->elif_count; i++) {
                if (!stmt_always_returns(is->elif_bodies[i])) return false;
            }
            return stmt_always_returns(is->body) &&
                   stmt_always_returns(is->else_body);
        }
        case IRON_NODE_MATCH: {
            /* A match without else must be exhaustive (E0224 otherwise), so
             * it always returns when every arm, and the else arm if any,
             * does. */
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            if (ms->case_count == 0 && !ms->else_body) return false;
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (!mc || !stmt_always_returns(mc->body)) return false;
            }
            return !ms->else_body || stmt_always_returns(ms->else_body);
        }
        default:
            return false;
    }
}

/* Like stmt_always_returns, but `break` and `continue` leave too: the code
 * after an `if x == null { continue }` sees x narrowed. (Only for
 * narrowing; a missing return is still a missing return.) */
static bool stmt_always_exits(Iron_Node *node) {
    if (!node) return false;
    switch ((int)node->kind) {
        case IRON_NODE_RETURN:
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
        case IRON_NODE_ERROR:   /* a statement that failed to parse (already reported) */
            return true;
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)node;
            if (b->stmt_count == 0) return false;
            return stmt_always_exits(b->stmts[b->stmt_count - 1]);
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            /* if-else with BOTH arms terminating always returns. */
            if (!is->else_body) return false;
            for (int i = 0; i < is->elif_count; i++) {
                if (!stmt_always_exits(is->elif_bodies[i])) return false;
            }
            return stmt_always_exits(is->body) &&
                   stmt_always_exits(is->else_body);
        }
        case IRON_NODE_MATCH: {
            /* A match without else must be exhaustive (E0224 otherwise), so
             * it always returns when every arm, and the else arm if any,
             * does. */
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            if (ms->case_count == 0 && !ms->else_body) return false;
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (!mc || !stmt_always_exits(mc->body)) return false;
            }
            return !ms->else_body || stmt_always_exits(ms->else_body);
        }
        default:
            return false;
    }
}

/* Narrow the bindings `cond` proves something about, for the code that runs
 * when `cond` evaluates to `truth`: `x != null` / `x == null` narrow a T?
 * binding to T, `x is T` narrows an interface binding to a view of T, and
 * `not`, `and` (when true) and `or` (when false) combine them. */
static void narrow_for_cond(TypeCtx *ctx, Iron_Node *cond, bool truth) {
    if (!cond) return;
    if (cond->kind == IRON_NODE_UNARY) {
        Iron_UnaryExpr *ue = (Iron_UnaryExpr *)cond;
        if ((int)ue->op == (int)IRON_TOK_NOT) narrow_for_cond(ctx, ue->operand, !truth);
        return;
    }
    if (cond->kind == IRON_NODE_BINARY) {
        Iron_BinaryExpr *be = (Iron_BinaryExpr *)cond;
        if (((int)be->op == (int)IRON_TOK_AND && truth) ||
            ((int)be->op == (int)IRON_TOK_OR && !truth)) {
            narrow_for_cond(ctx, be->left, truth);
            narrow_for_cond(ctx, be->right, truth);
            return;
        }
        const char *name = NULL;
        int dir = classify_null_check(ctx, cond, &name);
        if (dir == 0 || !name || (dir == 1) != truth) return;
        /* The place's declared type: a binding's symbol type, or the
         * checked field's own type (already narrowed reads keep their
         * unwrapped type, so consult the map first). */
        Iron_Node *side = (be->right && be->right->kind == IRON_NODE_NULL_LIT) ? be->left : be->right;
        Iron_Type *t = NULL;
        if (side && side->kind == IRON_NODE_IDENT) {
            Iron_Symbol *sym = tc_lookup(ctx, name);
            t = sym ? sym->type : NULL;
        } else if (side) {
            t = ((Iron_ExprNode *)side)->resolved_type;
        }
        if (t && t->kind == IRON_TYPE_NULLABLE) narrowing_set(ctx, name, t->nullable.inner);
        return;
    }
    if (cond->kind == IRON_NODE_IS && truth) {
        /* Only an interface value narrows (#179): a concrete value's test
         * is a constant and its type is already known. */
        Iron_IsExpr *ie = (Iron_IsExpr *)cond;
        const char *ikey = ie->expr ? narrowing_key(ctx, ie->expr) : NULL;
        if (!ikey || !ie->type_name) return;
        Iron_Type *opt = ((Iron_ExprNode *)ie->expr)->resolved_type;
        if (opt && opt->kind == IRON_TYPE_NULLABLE) opt = opt->nullable.inner;
        if (!opt || opt->kind != IRON_TYPE_INTERFACE) return;
        Iron_Symbol *type_sym = iron_scope_lookup(ctx->global_scope, ie->type_name);
        if (!type_sym || (type_sym->sym_kind != IRON_SYM_TYPE &&
                          type_sym->sym_kind != IRON_SYM_INTERFACE)) return;
        narrowing_set(ctx, ikey, type_sym->type);
    }
}

/* Phase 4 Plan 04-01 (EDIT-07): missing-return walker.
 *
 * Emits IRON_ERR_MISSING_RETURN (code 236) with a type-appropriate
 * "return 0" / "return 0.0" / "return false" / "return \"\""
 * suggestion when a non-void function body does not demonstrably return
 * on every path. (Phase 5 Plan 05-05: semicolon-free -- Iron grammar
 * rejects trailing `;` on return statements.)
 *
 * The walker is intentionally conservative — it only fires when the
 * function has a non-void declared return type and the body's terminal
 * statement is NOT a return (and not an if-else where both arms return).
 * This mirrors rustc's "not all control paths return a value" check. */
static void check_missing_return_body(TypeCtx *ctx, Iron_Type *rt,
                                      Iron_Node *body, const char *filename) {
    if (!rt || rt->kind == IRON_TYPE_VOID || rt->kind == IRON_TYPE_ERROR) return;

    /* Extern functions have no body to check. */
    if (!body) return;
    /* Runtime stubs have intentionally empty bodies: stdlib wrapper files
     * (implemented in the C runtime) and the `.iron-stub` companions of
     * `type = "lib"` packages (implemented in the package's archive). The
     * @file: lexer directive tags each decl's span with its source file. */
    if (body->kind == IRON_NODE_BLOCK &&
        ((Iron_Block *)body)->stmt_count == 0 &&
        iron_stdlib_origin_is_stub_file(filename)) {
        return;
    }
    if (stmt_always_returns(body)) return;

    /* Pick a type-appropriate "zero" return snippet. Skip emit for types
     * without an obvious zero (objects, enums, arrays) — Plan 04-04's code
     * action handler treats the absence of a suggestion as "no quickfix".
     *
     * Phase 5 Plan 05-05 (D-07 fmt-clean gate): Iron grammar does not
     * accept trailing semicolons on return statements (parser errors
     * with "expected expression" on `return 0;`). Earlier seeds used
     * "return 0;" which was both invalid Iron source AND broke the
     * missing_return quickfix's post-apply fmt-cleanliness. Emit
     * canonical semicolon-free forms. */
    const char *zero = NULL;
    switch ((int)rt->kind) {
        case IRON_TYPE_INT:
        case IRON_TYPE_INT8:
        case IRON_TYPE_INT16:
        case IRON_TYPE_INT32:
        case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:
        case IRON_TYPE_UINT8:
        case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32:
        case IRON_TYPE_UINT64:
            zero = "return 0"; break;
        case IRON_TYPE_FLOAT:
        case IRON_TYPE_FLOAT32:
        case IRON_TYPE_FLOAT64:
            zero = "return 0.0"; break;
        case IRON_TYPE_BOOL:
            zero = "return false"; break;
        case IRON_TYPE_STRING:
            zero = "return \"\""; break;
        default:
            /* No obvious zero; emit without a suggestion. */
            break;
    }

    /* Use the body's span so the squiggle highlights the whole function body
     * rather than just the decl header. */
    Iron_Span emit_span = body->span;

    if (zero) {
        emit_error(ctx, IRON_ERR_MISSING_RETURN, emit_span,
                   "function may reach end without returning a value", zero);
    } else {
        /* No well-defined zero snippet; synthesize a type-name-ish suggestion
         * so .suggestion is non-NULL (every P1 emit-site seeds .suggestion).
         *
         * Phase 5 Plan 05-05: semicolon-free forms -- Iron grammar does
         * not accept trailing `;`. */
        const char *fallback = iron_type_to_string(rt, ctx->arena);
        if (!fallback) fallback = "<value>";
        size_t sug_len = strlen("return ") + strlen(fallback)
                         + strlen("(...)") + 1;
        char *sug = (char *)iron_arena_alloc(ctx->arena, sug_len, 1);
        if (sug) {
            snprintf(sug, sug_len, "return %s(...)", fallback);
            emit_error(ctx, IRON_ERR_MISSING_RETURN, emit_span,
                       "function may reach end without returning a value",
                       sug);
        } else {
            emit_error(ctx, IRON_ERR_MISSING_RETURN, emit_span,
                       "function may reach end without returning a value",
                       "return <value>");
        }
    }
}

static void check_missing_return(TypeCtx *ctx, Iron_FuncDecl *fd) {
    if (!fd) return;
    check_missing_return_body(ctx, fd->resolved_return_type, fd->body,
                              fd->span.filename);
}

/* Methods get the same check. An empty non-void user method used to be
 * treated as a runtime stub and reached lowering, which failed with an
 * internal return-type error. */
static void check_missing_return_method(TypeCtx *ctx, Iron_MethodDecl *md) {
    if (!md || md->is_synth_accessor) return;
    check_missing_return_body(ctx, md->resolved_return_type, md->body,
                              md->span.filename);
}

/* ── Array extension method return type resolution ──────────────────────── */

/* A plain type name in a list method's signature (`T`, `U`, `Bool`, `T?`)
 * for the call on a list of `elem`: the list's element type for the
 * extension's own T, what the other arguments bound for a method type
 * parameter, NULL when that is not known or the annotation is not a plain
 * name. */
static Iron_Type *array_ext_sig_type(TypeCtx *ctx, Iron_Node *ann, Iron_MethodDecl *ext,
                                     Iron_Type *elem, Iron_Type **bind) {
    if (!ann || ann->kind != IRON_NODE_TYPE_ANNOTATION) return NULL;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann;
    if (!ta->name || ta->is_func || ta->is_array || ta->is_tuple || ta->is_pointer ||
        ta->is_rc || ta->is_weak_rc || ta->generic_arg_count > 0)
        return NULL;
    Iron_Type *t = NULL;
    if (ext->elem_type_name && strcmp(ta->name, ext->elem_type_name) == 0) {
        t = elem;
    } else {
        bool generic = false;
        for (int i = 0; i < ext->generic_param_count && i < 16; i++) {
            Iron_Ident *gp = (Iron_Ident *)ext->generic_params[i];
            if (gp && gp->name && strcmp(gp->name, ta->name) == 0) {
                t = bind[i];
                generic = true;
            }
        }
        if (!generic) t = resolve_type_annotation(ctx, ann);
    }
    if (t && ta->is_nullable && t->kind != IRON_TYPE_NULLABLE)
        t = iron_type_make_nullable(ctx->arena, t);
    return t;
}

/* A list method's parameter type for the call on a list of `elem`:
 * array_ext_sig_type, and a function type built from those
 * (`func(U, T) -> U`). NULL when a part is not known. */
static Iron_Type *array_ext_param_type(TypeCtx *ctx, Iron_Node *ann, Iron_MethodDecl *ext,
                                       Iron_Type *elem, Iron_Type **bind) {
    if (!ann || ann->kind != IRON_NODE_TYPE_ANNOTATION) return NULL;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann;
    if (!ta->is_func) return array_ext_sig_type(ctx, ann, ext, elem, bind);
    Iron_Type **pts = NULL;
    if (ta->func_param_count > 0) {
        pts = (Iron_Type **)iron_arena_alloc(ctx->arena,
            (size_t)ta->func_param_count * sizeof(Iron_Type *), _Alignof(Iron_Type *));
        if (!pts) iron_oom_abort("typecheck.c:array_ext_param_type");
        for (int p = 0; p < ta->func_param_count; p++) {
            pts[p] = array_ext_sig_type(ctx, ta->func_params[p], ext, elem, bind);
            if (!pts[p]) return NULL;
        }
    }
    Iron_Type *ret = NULL;
    if (ta->func_return) {
        ret = array_ext_sig_type(ctx, ta->func_return, ext, elem, bind);
        if (!ret) return NULL;
    }
    return iron_type_make_func(ctx->arena, pts, ta->func_param_count, ret);
}

/* The arguments of a list method (`map`, `filter`, `reduce`, `forEach`)
 * against its declaration, as for any call: T is the list's element type,
 * a method type parameter is what the arguments bind, in order (`reduce`'s
 * init binds U; `map`'s U comes from the function passed). A lambda that
 * leaves out its types (`xs.filter(func(x) { return x > 1 })`) takes them
 * from the parameter first. A return type only the lambda could decide
 * (map's U) has to be written. */
static void check_array_ext_args(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                 Iron_MethodDecl *ext, Iron_Type *elem, int self_off,
                                 Iron_Type **bind) {
    int ngp = ext->generic_param_count;
    if (ngp > 16) return;
    /* The function argument binds first: its types are written, while
     * reduce's init may be a literal that takes the accumulator's type
     * (`reduce(0, func(a: Int64, x: Int) -> Int64 { ... })`). */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < mc->arg_count; i++) {
            if (i + self_off >= ext->param_count || !ext->params[i + self_off]) continue;
            Iron_Node *ann = ((Iron_Param *)ext->params[i + self_off])->type_ann;
            bool fn = ann && ann->kind == IRON_NODE_TYPE_ANNOTATION &&
                      ((Iron_TypeAnnotation *)ann)->is_func;
            if (fn != (pass == 0)) continue;
            if (lambda_omits_types(mc->args[i]))
                unify_lambda_written_types(ctx, ann, mc->args[i], ext->generic_params, ngp, bind);
            else
                unify_generic(ann, check_expr(ctx, mc->args[i]), ext->generic_params, ngp, bind);
        }
    }
    for (int i = 0; i < mc->arg_count; i++) {
        Iron_Node *arg = mc->args[i];
        if (!lambda_omits_types(arg) || ((Iron_ExprNode *)arg)->resolved_type) continue;
        if (i + self_off >= ext->param_count || !ext->params[i + self_off]) continue;
        Iron_Node *ann = ((Iron_Param *)ext->params[i + self_off])->type_ann;
        if (!ann || ann->kind != IRON_NODE_TYPE_ANNOTATION) continue;
        Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann;
        Iron_LambdaExpr *le = (Iron_LambdaExpr *)arg;
        if (!ta->is_func || ta->func_param_count != le->param_count) continue;
        Iron_Type **pts = NULL;
        if (le->param_count > 0) {
            pts = (Iron_Type **)iron_arena_alloc(ctx->arena,
                (size_t)le->param_count * sizeof(Iron_Type *), _Alignof(Iron_Type *));
            if (!pts) return;
            for (int p = 0; p < le->param_count; p++)
                pts[p] = array_ext_sig_type(ctx, ta->func_params[p], ext, elem, bind);
        }
        Iron_Type *ret = NULL;
        if (ta->func_return) {
            ret = array_ext_sig_type(ctx, ta->func_return, ext, elem, bind);
            if (!ret && !le->return_type) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "cannot infer the return type of the lambda passed to '%s'",
                         mc->method ? mc->method : "?");
                emit_error(ctx, IRON_ERR_LAMBDA_PARAM_TYPE, arg->span, msg,
                           "write it, e.g. func(x) -> Int { ... }");
                ret = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
        }
        ctx->lambda_expected_type = iron_type_make_func(ctx->arena, pts, le->param_count, ret);
        check_expr(ctx, arg);
    }
    /* Each argument against its parameter: a lambda that writes its types
     * (`xs.map(func(x: String) -> String { ... })` on an [Int]), a function
     * value and reduce's init were accepted whatever their type. */
    for (int i = 0; i < mc->arg_count; i++) {
        Iron_Node *arg = mc->args[i];
        if (!arg || i + self_off >= ext->param_count || !ext->params[i + self_off]) continue;
        Iron_Node *ann = ((Iron_Param *)ext->params[i + self_off])->type_ann;
        Iron_Type *pt = array_ext_param_type(ctx, ann, ext, elem, bind);
        Iron_Type *at = ((Iron_ExprNode *)arg)->resolved_type;
        if (!at) at = check_expr(ctx, arg);
        if (!pt || !at || pt->kind == IRON_TYPE_ERROR || at->kind == IRON_TYPE_ERROR ||
            type_mentions_generic(pt))
            continue;
        if (is_int_literal_narrowing(pt, at, arg)) {
            ((Iron_IntLit *)arg)->resolved_type = pt;
            continue;
        }
        if (literal_range_error(ctx, pt, at, arg)) continue;
        if (!types_assignable(pt, at)) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "argument %d of '%s' type mismatch: expected '%s', got '%s'", i + 1,
                     mc->method ? mc->method : "?",
                     iron_type_to_string(pt, ctx->arena),
                     iron_type_to_string(at, ctx->arena));
            emit_error(ctx, IRON_ERR_ARG_TYPE, arg->span, msg,
                       conversion_hint(ctx, pt, at));
        }
    }
}

/* Resolve the return type of a method call on an array by searching for a
 * matching array extension method declaration (func [T].method(...)).
 * Returns the resolved type, or NULL if no matching extension was found
 * (caller should fall back to heuristics). */
static Iron_Type *resolve_array_ext_method(TypeCtx *ctx,
                                           Iron_MethodCallExpr *mc,
                                           Iron_Type *arr_type) {
    if (!ctx->program || !arr_type) return NULL;
    Iron_Type *elem_type = arr_type->array.elem;
    const char *method = mc->method;

    /* The parser files every list extension under the type "__Array". */
    int ext_n = 0;
    Iron_MethodDecl **exts = iron_method_index_methods(tc_methods(ctx), "__Array", method, &ext_n);
    for (int m = 0; m < ext_n; m++) {
        Iron_MethodDecl *ext = exts[m];
        if (!ext->is_array_extension) continue;

        /* Found matching extension method. Its argument count: `xs.sum(1.5)`
         * was accepted and failed in the C compiler. */
        Iron_Type *bind[16] = {0};
        {
            int self_off = (ext->param_count > 0 && ext->params[0] &&
                            ext->params[0]->kind == IRON_NODE_PARAM &&
                            ((Iron_Param *)ext->params[0])->name &&
                            strcmp(((Iron_Param *)ext->params[0])->name, "self") == 0) ? 1 : 0;
            int want = ext->param_count - self_off;
            if (want >= 0 && mc->arg_count != want) {
                char msg[256];
                snprintf(msg, sizeof(msg), "list method '%s' expects %d argument(s), got %d",
                         method, want, mc->arg_count);
                emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                return iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            check_array_ext_args(ctx, mc, ext, elem_type, self_off, bind);
        }
        /* Resolve return type. */

        /* Type error: sum() on non-numeric arrays */
        if (strcmp(method, "sum") == 0 && elem_type) {
            if (elem_type->kind != IRON_TYPE_INT && elem_type->kind != IRON_TYPE_INT32 &&
                elem_type->kind != IRON_TYPE_FLOAT) {
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TYPE_MISMATCH, mc->span,
                               "sum() requires [Int] or [Float] array", NULL);
            }
        }

        if (!ext->return_type) {
            return iron_type_make_primitive(IRON_TYPE_VOID);
        }

        Iron_TypeAnnotation *ret_ann = (ext->return_type->kind == IRON_NODE_TYPE_ANNOTATION)
            ? (Iron_TypeAnnotation *)ext->return_type : NULL;

        if (ret_ann && ret_ann->is_array) {
            /* Return type is [SomeType] */
            const char *inner = ret_ann->name;
            if (inner && ext->elem_type_name && strcmp(inner, ext->elem_type_name) == 0) {
                /* [T] -> the input's element type (filter). The result is a
                 * list: a fixed-size array or bounded vector cannot stand
                 * for a selection of its own elements. */
                if (arr_type->array.size >= 0 || arr_type->array.is_bounded)
                    return iron_type_make_array(ctx->arena, elem_type, -1, false);
                return arr_type;
            } else {
                /* [U] -> infer U from lambda return type in first arg (map).
                 * A lambda typed against the parameter keeps that type: a
                 * second check would have no parameter to take it from. */
                Iron_Type *inferred_u = NULL;
                if (mc->arg_count > 0) {
                    Iron_Type *arg0_type = ((Iron_ExprNode *)mc->args[0])->resolved_type;
                    if (!arg0_type) arg0_type = check_expr(ctx, mc->args[0]);
                    if (arg0_type && arg0_type->kind == IRON_TYPE_FUNC) {
                        inferred_u = arg0_type->func.return_type;
                    }
                }
                if (type_is_tuple_elem(inferred_u)) {
                    /* `xs.map(f)` with f returning a tuple would be a
                     * list of tuples, which no list type can name. */
                    report_tuple_list(ctx, mc->span);
                    return iron_type_make_primitive(IRON_TYPE_ERROR);
                }
                if (inferred_u) {
                    return iron_type_make_array(ctx->arena, inferred_u, -1, false);
                }
                return arr_type;
            }
        } else if (ret_ann && ret_ann->name) {
            /* Scalar return type */
            if (ext->elem_type_name && strcmp(ret_ann->name, ext->elem_type_name) == 0) {
                /* T -> element type (sum) */
                return elem_type ? elem_type : iron_type_make_primitive(IRON_TYPE_INT);
            } else {
                /* U -> what the arguments bound (reduce), else the init's type */
                Iron_Type *inferred_u = NULL;
                for (int g = 0; g < ext->generic_param_count && g < 16; g++) {
                    Iron_Ident *gp = (Iron_Ident *)ext->generic_params[g];
                    if (gp && gp->name && strcmp(gp->name, ret_ann->name) == 0)
                        inferred_u = bind[g];
                }
                if (inferred_u && ret_ann->is_nullable && inferred_u->kind != IRON_TYPE_NULLABLE)
                    inferred_u = iron_type_make_nullable(ctx->arena, inferred_u);
                if (!inferred_u && mc->arg_count > 0) {
                    inferred_u = check_expr(ctx, mc->args[0]);
                }
                return inferred_u ? inferred_u : iron_type_make_primitive(IRON_TYPE_VOID);
            }
        }
        return iron_type_make_primitive(IRON_TYPE_VOID);
    }
    return NULL;  /* no matching extension found */
}

/* Phase 56 Plan 02: Human-readable type name for diagnostics.
 * iron_type_to_string returns "<object>" / "<interface>" for object and
 * interface types (no decl name). This helper fetches the decl name directly
 * so error messages contain "Circle" and "Square" (the named types users
 * wrote) rather than "<object>". Falls back to iron_type_to_string for other
 * kinds. */
static const char *type_display_name(const Iron_Type *t, Iron_Arena *arena) {
    if (!t) return "unknown";
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name) {
        return t->object.decl->name;
    }
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl &&
        t->interface.decl->name) {
        return t->interface.decl->name;
    }
    const char *s = iron_type_to_string(t, arena);
    return s ? s : "unknown";
}

/* Phase 56 Plan 02: Push arg-type compatibility check.
 * Returns true if `arg_type` can be pushed onto an array whose element type
 * is `elem_type`. Prevents silent miscompilation where a mono-collapsed
 * collection (e.g. `var shapes = [Circle(1)]` narrowed to [Circle]) accepts
 * a heterogeneous push like `shapes.push(Square(2))`: before Plan 01, this
 * was caught indirectly by a C codegen error on the undeclared
 * Iron_List_Iron_Circle_push symbol; after Plan 01 the codegen path succeeds,
 * so the type checker must validate the arg-elem match itself.
 *
 * Rules:
 *   - Permissive on NULL or ERROR types (lets other diagnostics fire first).
 *   - Primitive kinds must match exactly (Int == Int, not Int == Int32).
 *   - Object == Object requires identical decl pointers (Circle == Circle).
 *   - Object arg into Interface elem is allowed iff the object's decl lists
 *     the interface in implements_names.
 *   - Interface == Interface requires identical decl pointers.
 *   - All other combinations (e.g. primitive arg into object elem) reject.
 */
static bool push_type_compatible(const Iron_Type *elem_type,
                                 const Iron_Type *arg_type) {
    if (!elem_type || !arg_type) return true;
    if (elem_type->kind == IRON_TYPE_ERROR || arg_type->kind == IRON_TYPE_ERROR) {
        return true;
    }

    /* Exact structural match (primitive singletons, func types, arrays, etc.) */
    if (iron_type_equals(elem_type, arg_type)) return true;

    /* Object == Object: same decl required. iron_type_equals should cover
     * this, but we double-check in case two Iron_Type values reference the
     * same decl via different allocations. */
    if (elem_type->kind == IRON_TYPE_OBJECT && arg_type->kind == IRON_TYPE_OBJECT) {
        return elem_type->object.decl == arg_type->object.decl;
    }

    /* Interface elem accepting an object arg: the object's decl must list the
     * interface in implements_names. */
    if (elem_type->kind == IRON_TYPE_INTERFACE &&
        arg_type->kind == IRON_TYPE_OBJECT &&
        elem_type->interface.decl && arg_type->object.decl) {
        const char *iface_name = elem_type->interface.decl->name;
        Iron_ObjectDecl *od = arg_type->object.decl;
        if (!iface_name) return false;
        for (int i = 0; i < od->implements_count; i++) {
            if (od->implements_names[i] &&
                strcmp(od->implements_names[i], iface_name) == 0) {
                return true;
            }
        }
        return false;
    }

    /* Interface elem accepting an interface arg: same decl pointer. */
    if (elem_type->kind == IRON_TYPE_INTERFACE &&
        arg_type->kind == IRON_TYPE_INTERFACE) {
        return elem_type->interface.decl == arg_type->interface.decl;
    }

    /* A `T?` element takes `null`, a `T` (wrapped on the way in) or a `T?`. */
    if (elem_type->kind == IRON_TYPE_NULLABLE)
        return types_assignable(elem_type, arg_type);

    /* Anything else: reject, surface as diagnostic. */
    return false;
}

/* An [T, unordered] list keeps each implementor's elements together and
 * reorders them freely, so its elements have no position to index. */
static void report_unordered_position(TypeCtx *ctx, Iron_Span span) {
    emit_error(ctx, IRON_ERR_UNORDERED_POSITION, span,
               "an unordered list has no element positions",
               "iterate it with `for`, or use an ordered list [T] to index it");
}

/* The builtin list methods that need no element position. Any other
 * builtin is E0329 on an [T, unordered] list, so one added later is
 * rejected until it is listed here (#1585: pop was accepted). */
static bool unordered_list_allows(const char *m) {
    static const char *const allowed[] = {
        "len", "push", "clear", "contains", "sort", "copy", "take", "free",
    };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
        if (strcmp(m, allowed[i]) == 0) return true;
    return false;
}

/* Heuristic fallback for built-in array methods (push, pop, len, etc.)
 * that don't have explicit extension method declarations yet. */
static Iron_Type *resolve_array_builtin_method(const char *method,
                                               Iron_Type *arr_type) {
    Iron_Type *elem = arr_type->array.elem
        ? arr_type->array.elem : iron_type_make_primitive(IRON_TYPE_VOID);
    if (strcmp(method, "len") == 0) {
        return iron_type_make_primitive(IRON_TYPE_INT);
    } else if (strcmp(method, "push") == 0 || strcmp(method, "set") == 0 ||
               strcmp(method, "free") == 0 || strcmp(method, "sort") == 0 ||
               strcmp(method, "reverse") == 0 || strcmp(method, "insert") == 0 ||
               strcmp(method, "clear") == 0) {
        return iron_type_make_primitive(IRON_TYPE_VOID);
    } else if (strcmp(method, "get") == 0 || strcmp(method, "pop") == 0 ||
               strcmp(method, "remove") == 0) {
        return elem;
    } else if (strcmp(method, "contains") == 0) {
        return iron_type_make_primitive(IRON_TYPE_BOOL);
    } else if (strcmp(method, "copy") == 0 || strcmp(method, "take") == 0) {
        /* Explicit duplication / transfer (#174): a new list of the same type. */
        return arr_type;
    } else if (strcmp(method, "get_unchecked") == 0) {
        /* 2026-07 UNCHK-IDX: same typing as get — element type. */
        return elem;
    } else if (strcmp(method, "set_unchecked") == 0) {
        /* 2026-07 UNCHK-IDX: same typing as set — Void. */
        return iron_type_make_primitive(IRON_TYPE_VOID);
    }
    /* Unknown names used to type as the array itself, so `xs.bogus()` and
     * never-implemented methods passed the checker and failed in C. */
    return NULL;
}

static void check_mutating_receiver(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                    Iron_Node *receiver);

/* The nocopy type a list element is or holds, also through nested lists
 * and tables: duplicating the element would copy it (#1313). */
static const Iron_Type *nocopy_element(const Iron_Type *t) {
    return iron_type_held_nocopy_part(t);
}

/* Type a builtin list method call: result type, arity and argument types.
 * `contains` needs element equality and `sort` an ordering, which only the
 * numeric, Bool (contains) and String element types have. */
static Iron_Type *check_array_builtin_call(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                           Iron_Type *arr_type) {
    const char *m = mc->method ? mc->method : "";
    mc->is_builtin_len = strcmp(m, "len") == 0;
    Iron_Type *result = resolve_array_builtin_method(m, arr_type);
    if (!result) {
        char msg[256];
        snprintf(msg, sizeof(msg), "no method '%s' on '%s'", m,
                 iron_type_to_string(arr_type, ctx->arena));
        emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                   "list methods: len, push, pop, get, set, insert, remove, "
                   "clear, reverse, contains, sort, copy, take, map, filter, "
                   "reduce, forEach, sum");
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    /* copy() duplicates a dynamic list and take() moves its buffer out,
     * leaving the receiver empty, so take() needs a mutable receiver.
     * Fixed-size arrays and bounded vectors are plain values. */
    if (strcmp(m, "copy") == 0 || strcmp(m, "take") == 0) {
        if (arr_type->array.size >= 0 || arr_type->array.is_bounded) {
            char msg[256];
            snprintf(msg, sizeof(msg), "'%s' is only available on dynamic lists, not '%s'",
                     m, iron_type_to_string(arr_type, ctx->arena));
            emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                       "fixed-size arrays and bounded vectors are copied by value");
            return result;
        }
        if (m[0] == 'c' && nocopy_element(arr_type->array.elem))
            iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, false,
                               nocopy_element(arr_type->array.elem),
                               "copy()", "use take() on a mutable list to transfer its elements, or store shared references to share them");
        if (m[0] == 't') check_array_mutable(ctx, mc->object, mc->span, "take from");
    }
    /* A fixed-size array [T; N] keeps its length: push, pop, insert, remove
     * and clear used to compile and change it. */
    if (arr_type->array.size >= 0 && !arr_type->array.is_bounded &&
        (strcmp(m, "push") == 0 || strcmp(m, "pop") == 0 ||
         strcmp(m, "insert") == 0 || strcmp(m, "remove") == 0 ||
         strcmp(m, "clear") == 0)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "'%s' would change the length of fixed-size array '%s'",
                 m, iron_type_to_string(arr_type, ctx->arena));
        emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                   "use a dynamic list [T] or a bounded vector [T; <=N]");
        return result;
    }
    if (arr_type->array.is_unordered && !unordered_list_allows(m)) {
        report_unordered_position(ctx, mc->span);
        return result;
    }
    if (strcmp(m, "push") == 0 || strcmp(m, "pop") == 0 || strcmp(m, "insert") == 0 ||
        strcmp(m, "remove") == 0 || strcmp(m, "clear") == 0 || strcmp(m, "take") == 0)
        (void)iterated_collection_changed(ctx, mc->object, mc->span,
                                    strcmp(m, "push") == 0 || strcmp(m, "insert") == 0
                                        ? "add to" : "remove from");
    /* Mutating a list or array needs a mutable path to it (#174). */
    if (strcmp(m, "push") == 0 || strcmp(m, "pop") == 0 || strcmp(m, "set") == 0 ||
        strcmp(m, "insert") == 0 || strcmp(m, "remove") == 0 ||
        strcmp(m, "clear") == 0 || strcmp(m, "reverse") == 0 ||
        strcmp(m, "sort") == 0 || strcmp(m, "set_unchecked") == 0) {
        check_array_mutable(ctx, mc->object, mc->span, "modify");
    }
    /* get_unchecked / set_unchecked and push keep their dedicated checks
     * (push's argument type; its count is checked here: `xs.push()` was
     * accepted and failed in the C compiler). */
    if (strcmp(m, "push") == 0 && mc->arg_count != 1) {
        char msg[256];
        snprintf(msg, sizeof(msg), "list method 'push' expects 1 argument(s), got %d",
                 mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
        return result;
    }
    if (strcmp(m, "get_unchecked") == 0 || strcmp(m, "set_unchecked") == 0 ||
        strcmp(m, "push") == 0)
        return result;

    Iron_Type *elem = arr_type->array.elem;
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *want[2] = { NULL, NULL };
    int nwant = 0;
    if (strcmp(m, "get") == 0 || strcmp(m, "remove") == 0) {
        want[0] = int_t; nwant = 1;
    } else if (strcmp(m, "set") == 0 || strcmp(m, "insert") == 0) {
        want[0] = int_t; want[1] = elem; nwant = 2;
    } else if (strcmp(m, "contains") == 0) {
        want[0] = elem; nwant = 1;
    }
    if (mc->arg_count != nwant) {
        char msg[256];
        snprintf(msg, sizeof(msg), "list method '%s' expects %d argument(s), got %d",
                 m, nwant, mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
        return result;
    }
    for (int i = 0; i < nwant; i++) {
        /* Each argument is checked against the type it is wanted as: an
         * element argument takes the element type as its expected type, as
         * push's does. Reading the type an earlier check left kept what a
         * check without expected type gave it: `xs.insert(0, Mb.No)` was
         * an Mb[<null>] and `xs.insert(0, Mb.So(A(1)))` an Mb[A] for an
         * [Mb[I]] (#1272). */
        Iron_Type *at = !mc->args[i] ? NULL
                      : want[i] && want[i]->kind != IRON_TYPE_ERROR
                          ? check_expected(ctx, &mc->args[i], want[i], "the element", false)
                          : ((Iron_ExprNode *)mc->args[i])->resolved_type;
        if (!want[i] || !at || at->kind == IRON_TYPE_ERROR ||
            want[i]->kind == IRON_TYPE_ERROR) continue;
        if (is_int_literal_narrowing(want[i], at, mc->args[i])) {
            ((Iron_IntLit *)mc->args[i])->resolved_type = want[i];
            continue;
        }
        if (literal_range_error(ctx, want[i], at, mc->args[i])) continue;
        if (!types_assignable(want[i], at)) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "argument %d type mismatch: expected '%s', got '%s'", i + 1,
                     iron_type_to_string(want[i], ctx->arena),
                     iron_type_to_string(at, ctx->arena));
            emit_error(ctx, IRON_ERR_ARG_TYPE, mc->args[i]->span, msg,
                       conversion_hint(ctx, want[i], at));
        }
    }
    bool is_sort = strcmp(m, "sort") == 0;
    if ((is_sort || strcmp(m, "contains") == 0) && elem) {
        /* contains on a `T?` list compares like on a [T] list, and a null
         * probe matches the null elements. */
        Iron_Type *ce = (!is_sort && elem->kind == IRON_TYPE_NULLABLE && elem->nullable.inner)
                        ? elem->nullable.inner : elem;
        bool ok = iron_type_is_integer(ce) || iron_type_is_float(ce) ||
                  ce->kind == IRON_TYPE_STRING ||
                  (!is_sort && ce->kind == IRON_TYPE_BOOL);
        if (!ok) {
            char msg[256];
            snprintf(msg, sizeof(msg), "'%s' is not available on '%s'", m,
                     iron_type_to_string(arr_type, ctx->arena));
            emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                       is_sort ? "sort needs numeric or String elements"
                               : "contains needs numeric, Bool or String elements");
        }
    }
    return result;
}

/* 2026-07 UNCHK-IDX: strict-form validation for the per-site unchecked
 * indexing intrinsics `xs.get_unchecked(i)` / `xs.set_unchecked(i, v)` on
 * array-typed receivers ([T], [T; N], [T; <=N]). Recognized BY NAME here
 * (the Box.new/unwrap + container-method precedent, STDLIB-CONTAINERS.md §5)
 * — no grammar change; the spelling is visible + greppable at every call
 * site. Unlike the legacy get/set heuristics (which silently accept any
 * arity/argument), an unsafe surface gets no slack:
 *   - wrong arity            → E0216 IRON_ERR_ARG_COUNT (the established
 *                              call-arity class)
 *   - non-integer index      → E0202 IRON_ERR_TYPE_MISMATCH, wording
 *                              mirrors the BOUNDS-03 `xs[i]` index check
 *   - set value vs elem type → E0202, mirrors the Phase 56 push validation
 * Called from BOTH array method-call arms (ident + chained receiver) so
 * LSP/check parity holds. check_expr is idempotent — args were already
 * checked; re-checking only fetches resolved types. */
static void check_unchecked_index_intrinsic(TypeCtx *ctx,
                                            Iron_MethodCallExpr *mc,
                                            Iron_Type *arr_type) {
    if (!mc || !mc->method || !arr_type) return;
    bool is_get = strcmp(mc->method, "get_unchecked") == 0;
    bool is_set = strcmp(mc->method, "set_unchecked") == 0;
    if (!is_get && !is_set) return;

    int want = is_get ? 1 : 2;
    if (mc->arg_count != want) {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "%s expects exactly %d argument%s (%s), got %d",
                 mc->method, want, want == 1 ? "" : "s",
                 is_get ? "index" : "index, value", mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg,
                   "per-site unchecked indexing: xs.get_unchecked(i) reads, "
                   "xs.set_unchecked(i, v) writes");
        return;
    }

    Iron_Type *idx_t = check_expr(ctx, mc->args[0]);
    if (idx_t && idx_t->kind != IRON_TYPE_ERROR &&
        !iron_type_is_integer(idx_t)) {
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->args[0]->span,
                   "array index must be an integer type", NULL);
    }

    if (is_set && arr_type->array.elem) {
        /* The value takes the element type as its expected type, as push's
         * does (`xs.set_unchecked(i, Mb.No)` on a [Mb[Int]], #1272). */
        Iron_Type *val_t = check_expected(ctx, &mc->args[1], arr_type->array.elem,
                                          "the element", false);
        if (val_t && val_t->kind != IRON_TYPE_ERROR &&
            !push_type_compatible(arr_type->array.elem, val_t)) {
            const char *expected_s = type_display_name(
                arr_type->array.elem, ctx->arena);
            const char *actual_s = type_display_name(val_t, ctx->arena);
            char msg[512];
            snprintf(msg, sizeof(msg),
                "cannot store value of type '%s' into array of element "
                "type '%s' via set_unchecked",
                actual_s, expected_s);
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, msg, NULL);
        }
    }
}

/* ── Expression type inference ───────────────────────────────────────────── */

/* True for a node that is an expression producing a value (the range of
 * expression kinds in Iron_NodeKind, plus enum construction). */
static bool node_is_value_expression(const Iron_Node *n) {
    if (!n) return false;
    return (n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT) ||
           n->kind == IRON_NODE_ENUM_CONSTRUCT;
}

/* Whether a method body may change self: an assignment rooted at `self`,
 * a method call on `self` or a part of it, or `self` passed along. Field
 * reads do not count. Conservative: used only to suggest `readonly`. */
static Iron_Node *expr_root(Iron_Node *n) {
    while (n && (n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_INDEX))
        n = n->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)n)->object
                                              : ((Iron_IndexExpr *)n)->object;
    return n;
}
static bool is_self_ident(Iron_Node *n) {
    return n && n->kind == IRON_NODE_IDENT && ((Iron_Ident *)n)->name &&
           strcmp(((Iron_Ident *)n)->name, "self") == 0;
}
static bool touches_self_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *hit = (bool *)v->ctx;
    if (*hit) return false;
    if (n->kind == IRON_NODE_ASSIGN &&
        is_self_ident(expr_root(((Iron_AssignStmt *)n)->target))) *hit = true;
    else if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        if (is_self_ident(expr_root(mc->object))) *hit = true;
        for (int i = 0; i < mc->arg_count; i++)
            if (is_self_ident(expr_root(mc->args[i]))) *hit = true;
    } else if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        for (int i = 0; i < ce->arg_count; i++)
            if (is_self_ident(expr_root(ce->args[i]))) *hit = true;
    }
    return !*hit;
}
static bool method_may_change_self(Iron_MethodDecl *md) {
    /* A stub (stdlib declaration) or a synthesized accessor says nothing. */
    if (!md->body || md->is_synth_accessor || md->is_iface_default) return true;
    if (md->body->kind == IRON_NODE_BLOCK && ((Iron_Block *)md->body)->stmt_count == 0)
        return true;
    bool hit = false;
    Iron_Visitor v = { .ctx = &hit, .visit_node = touches_self_visit, .post_visit = NULL };
    iron_ast_walk(md->body, &v);
    return hit;
}

/* Help for a mutating call on an immutable receiver when the method only
 * looks mutating: declared without `readonly` but no implementation changes
 * self (`func area() -> Float { return self.s * self.s }`). Declaring it
 * readonly is then the fix, not `var`. NULL when that is not known. */
static bool is_readonly_compatible_type(const Iron_Type *t, TypeCtx *ctx);

static const char *readonly_hint(TypeCtx *ctx, Iron_Type *t, const char *method) {
    if (!ctx->program || !t || !method) return NULL;
    /* An instance of a generic method (`pick__Int`): the help names the
     * method as declared (it suggested `readonly func pick[Int](...)`). */
    const char *shown = method;
    Iron_Node *gdecl = strstr(method, "__")
        ? iron_generics_instance_of(method, NULL, NULL) : NULL;
    if (gdecl && gdecl->kind == IRON_NODE_METHOD_DECL &&
        ((Iron_MethodDecl *)gdecl)->method_name)
        shown = ((Iron_MethodDecl *)gdecl)->method_name;
    if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return NULL;
    const char *iface_name = NULL;
    const char *type_name = NULL;
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl)
        iface_name = t->interface.decl->name;
    else if (t->kind == IRON_TYPE_OBJECT && t->object.decl)
        type_name = t->object.decl->name;
    if (!iface_name && !type_name) return NULL;
    int seen = 0;
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *d = ctx->program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        const char *tn = od->is_patch ? od->target_type_name : od->name;
        if (!tn) continue;
        if (type_name) {
            if (strcmp(tn, type_name) != 0) continue;
        } else {
            bool implements = false;
            for (int k = 0; k < od->implements_count; k++)
                if (od->implements_names[k] &&
                    strcmp(od->implements_names[k], iface_name) == 0) implements = true;
            if (!implements) continue;
        }
        int mn = 0;
        Iron_MethodDecl **ms = iron_method_index_methods(tc_methods(ctx), tn, method, &mn);
        for (int j = 0; j < mn; j++) {
            Iron_MethodDecl *md = ms[j];
            if (md->is_readonly || md->is_pure) continue;
            if (method_may_change_self(md)) return NULL;
            /* A readonly method could not return this type (E0280): the
             * fix is `var`, not `readonly`. */
            if (md->resolved_return_type &&
                md->resolved_return_type->kind != IRON_TYPE_VOID &&
                !is_readonly_compatible_type(md->resolved_return_type, ctx))
                return NULL;
            seen++;
        }
    }
    if (seen == 0) return NULL;
    char buf[320];
    if (iface_name)
        snprintf(buf, sizeof(buf),
                 "'%s' does not change self in any implementation: declare it "
                 "`readonly func %s(...)` in '%s' and its implementations",
                 shown, shown, iface_name);
    else
        snprintf(buf, sizeof(buf),
                 "'%s' does not change self: declare it `readonly func %s(...)`",
                 shown, shown);
    return iron_arena_strdup(ctx->arena, buf, strlen(buf));
}

/* A call that mutates its receiver: the receiver's root binding must be
 * mutable. Marks it for the unused-var lint (so `var` is not reported as
 * removable) and reports E0235 when it is immutable, as concrete-object
 * method calls already do. Used for interface methods, which accepted
 * mutating calls through `val` bindings and read-only params, and for
 * bounded vectors, whose `val` push reached lowering as a poison
 * instruction. */
static void check_mutating_receiver(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                    Iron_Node *receiver) {
    if (reject_narrowed_view_write(ctx, receiver, mc->span)) return;
    Iron_Node *cur = receiver;
    bool via_element = false;
    for (;;) {
        /* Past a pointer, its checked or unchecked type decides, not the binding
         * holding it: `p.items.push(x)` with p: *unchecked T is a mutation of
         * the pointee. */
        Iron_Type *ct = cur ? ((Iron_ExprNode *)cur)->resolved_type : NULL;
        if (ct && ct->kind == IRON_TYPE_PTR) {
            if (!ct->ptr.is_unchecked)
                emit_error(ctx, IRON_ERR_MUT_CALL_ON_VAL, mc->span,
                           "cannot call mutable method through a read-only pointer",
                           "pass the owner to a var parameter to mutate it");
            return;
        }
        /* An rc handle refers to a shared object: the object's own fields
         * decide, as for field assignment, not the binding holding it. */
        if (ct && (ct->kind == IRON_TYPE_RC || ct->kind == IRON_TYPE_WEAK_RC)) return;
        if (cur && cur->kind == IRON_NODE_FIELD_ACCESS) {
            cur = ((Iron_FieldAccess *)cur)->object;
        } else if (cur && cur->kind == IRON_NODE_INDEX) {
            /* `cs[0].bump()` changes an element: the list must be mutable,
             * as for `cs[0].n = 1`. */
            via_element = true;
            cur = ((Iron_IndexExpr *)cur)->object;
        } else {
            break;
        }
    }
    if (!cur || cur->kind != IRON_NODE_IDENT) return;
    Iron_Ident *id = (Iron_Ident *)cur;
    Iron_Symbol *sym = id->resolved_sym;
    if (!sym && id->name) sym = tc_lookup(ctx, id->name);
    if (!sym || sym->sym_kind == IRON_SYM_TYPE) return;
    mark_requires_mutable(ctx, receiver);
    check_pure_param_write(ctx, receiver, mc->span);
    if (!sym->is_mutable) {
        char mmsg[256], mhelp[256];
        if (via_element)
            snprintf(mmsg, sizeof(mmsg),
                     "cannot call mutable method '%s' on an element of immutable list '%s'",
                     mc->method ? mc->method : "?", id->name ? id->name : "?");
        else
            snprintf(mmsg, sizeof(mmsg), "cannot call mutable method '%s' on immutable binding '%s'",
                     mc->method ? mc->method : "?", id->name ? id->name : "?");
        snprintf(mhelp, sizeof(mhelp), "declare '%s' with var instead of val", id->name ? id->name : "?");
        const char *ro = readonly_hint(ctx, ((Iron_ExprNode *)receiver)->resolved_type, mc->method);
        emit_error(ctx, IRON_ERR_MUT_CALL_ON_VAL, mc->span, mmsg,
                   ro ? ro : sym_is_loop_var(sym) ? LOOP_VAR_MUT_HELP : mhelp);
    }
}

/* Whether calling interface method `sig` can mutate the receiver. The
 * signature's own tier decides when it is readonly / pure; otherwise the
 * program is compiled whole, so every implementor is known: the call
 * mutates only if some implementation of the method is not readonly /
 * pure. (Interfaces commonly leave query methods like `area()` untiered
 * while every implementation is readonly.) */
static bool iface_call_may_mutate(TypeCtx *ctx, Iron_InterfaceDecl *iface,
                                  Iron_FuncDecl *sig) {
    if (sig->is_readonly || sig->is_pure) return false;
    if (!ctx->program || !iface || !iface->name || !sig->name) return true;
    return iron_method_index_iface_may_mutate(tc_methods(ctx), iface->name, sig->name);
}

/* Help for a call with the wrong number of arguments: the callee's
 * parameter list, `name(a: Int, b: String)`, from params[first..count). */
static const char *params_signature(TypeCtx *ctx, const char *name, Iron_Node **params,
                                    int count, int first, Iron_Type **types) {
    Iron_StrBuf sb = iron_strbuf_create(96);
    iron_strbuf_appendf(&sb, "it is declared as %s(", name ? name : "?");
    for (int i = first; i < count; i++) {
        Iron_Param *pp = (params && params[i] && params[i]->kind == IRON_NODE_PARAM)
                             ? (Iron_Param *)params[i] : NULL;
        Iron_Type *t = types ? types[i - first] : (pp ? pp->resolved_type : NULL);
        iron_strbuf_appendf(&sb, "%s", i > first ? ", " : "");
        if (pp && pp->name) iron_strbuf_appendf(&sb, "%s", pp->name);
        if (t) iron_strbuf_appendf(&sb, "%s%s", (pp && pp->name) ? ": " : "",
                                   iron_type_to_string(t, ctx->arena));
    }
    iron_strbuf_appendf(&sb, ")");
    const char *r = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    return r;
}

/* Keep the resolved integer parameter mode on this use of the binding.
 * E0325 needs to distinguish observing an index from writing it back. */
static void note_integer_argument(Iron_Node *arg, const Iron_Param *param,
                                  const Iron_Type *formal) {
    if (!arg || arg->kind != IRON_NODE_IDENT || !param || !formal ||
        !iron_type_is_integer(formal)) return;
    Iron_Ident *id = (Iron_Ident *)arg;
    id->integer_value_arg = !param->is_var && !param->is_mut_receiver;
    id->integer_writeback_arg = !id->integer_value_arg;
}

/* A `var` parameter of a method or init takes its argument by reference
 * (#433), as a free function's does: the argument must be a mutable place
 * (E0267), which the call mutates. */
static Iron_Type *check_parameter_value(TypeCtx *ctx, Iron_Node **slot, Iron_Type *type,
                                        Iron_Param *param) {
    if (param && param->is_var) return check_expected_value(ctx, *slot, type);
    return check_expected(ctx, slot, type, param ? param->name : "the parameter", true);
}

static void check_var_param_arg(TypeCtx *ctx, Iron_Param *pp, Iron_Node *arg) {
    if (!pp || pp->kind != IRON_NODE_PARAM || !pp->is_var || !arg) return;
    /* For the passes that count this as a write of the place (E0208). */
    if (arg->kind == IRON_NODE_IDENT) ((Iron_Ident *)arg)->is_var_arg = true;
    else if (arg->kind == IRON_NODE_FIELD_ACCESS) ((Iron_FieldAccess *)arg)->is_var_arg = true;
    else if (arg->kind == IRON_NODE_INDEX) ((Iron_IndexExpr *)arg)->is_var_arg = true;
    if (arg->kind == IRON_NODE_INDEX) {
        Iron_Type *indexed = check_expr(ctx, ((Iron_IndexExpr *)arg)->object);
        if (indexed && indexed->kind == IRON_TYPE_SIMD) {
            emit_error(ctx, IRON_ERR_PARM_VAR_SLOT_NEEDS_MUT, arg->span,
                       "a SIMD lane has no separate storage", "replace the lane with with(i, x)");
            return;
        }
    }
    mark_requires_mutable(ctx, arg);
    /* What the callee does with its `var` parameter is not read: giving
     * it the place is the write, as for the thread rule (6.9). */
    check_pure_param_write(ctx, arg, arg->span);
    if (arg->kind == IRON_NODE_IDENT) {
        Iron_Ident *id = (Iron_Ident *)arg;
        if (id->resolved_sym && id->resolved_sym->is_mutable) return;
    } else if (arg_source_is_mutable(ctx, arg)) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "cannot pass read-only argument to 'var' parameter '%s'",
             pp->name ? pp->name : "<unnamed>");
    emit_error(ctx, IRON_ERR_PARM_VAR_SLOT_NEEDS_MUT, arg->span, msg,
               "make the argument source mutable (declare as 'var')");
}

/* Check a method call's arguments against the declared parameters
 * params[first..count). Method calls used to skip this entirely:
 * `c.add("x")`, `c.add(1, 2)` and `Math.sqrt("hello")` all type-checked
 * and then failed in the C compiler, and a Float argument to an Int
 * parameter was silently truncated. */
static bool intr_coerce_view_arg(TypeCtx *ctx, Iron_Node **slot, Iron_Type *param_t);
static bool is_plain_list_literal(const Iron_Node *n);
static bool value_takes_expected_type(const Iron_Node *n);
static bool lambda_omits_types(const Iron_Node *n);
static void check_call_params(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                              Iron_Node **params, int count, int first,
                              const char *owner, const char *name) {
    int expected = count - first;
    if (expected < 0) return;
    if (mc->arg_count != expected) {
        char msg[256];
        snprintf(msg, sizeof(msg), "method '%s.%s' expects %d argument(s), got %d",
                 owner ? owner : "?", name ? name : "?", expected, mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg,
                   params_signature(ctx, name, params, count, first, NULL));
        return;
    }
    for (int i = 0; i < mc->arg_count; i++) {
        Iron_Node *pn = params[first + i];
        if (!pn || pn->kind != IRON_NODE_PARAM || !mc->args[i]) continue;
        Iron_Param *mp = (Iron_Param *)pn;
        /* `Self` in the callee's signature names the callee's type, not
         * the caller's. */
        const char *saved_enc = ctx->enclosing_type_name;
        if (owner && iron_type_ann_mentions_self(mp->type_ann)) ctx->enclosing_type_name = owner;
        /* A `var` parameter of a method or init takes its argument by
         * reference (#433), as a free function's does: the argument must
         * be a mutable place (E0267), which the call mutates. */
        check_var_param_arg(ctx, mp, mc->args[i]);
        Iron_Type *pt = resolve_type_annotation(ctx, mp->type_ann);
        note_integer_argument(mc->args[i], mp, pt);
        ctx->enclosing_type_name = saved_enc;
        Iron_Type *arg_resolved = ((Iron_ExprNode *)mc->args[i])->resolved_type;
        /* A list or tuple literal or an enum value takes its shape from
         * the parameter as it does in a function call: `null` and a plain
         * T fill a `T?` element or component, a variant takes the type
         * arguments its payload leaves open (`o.f([1, 2])` for an [Int?],
         * `o.f((null, 1))`, `o.g(Opt.None)`). */
        bool shaped = is_plain_list_literal(mc->args[i]);
        if (mc->args[i]->kind == IRON_NODE_ENUM_CONSTRUCT) shaped = true;
        /* So does a lambda that leaves out its types (`c.apply(func(x) {
         * return x * 2 })`), typed before the instance it calls existed. */
        if (lambda_omits_types(mc->args[i])) shaped = true;
        /* And `shared [..]`, `weak null` and a tuple or a payload holding
         * a list literal (`h.add(shared [])`, `h.add(Mb.So([]))`). */
        if (value_takes_expected_type(mc->args[i])) shaped = true;
        if (mc->args[i]->kind == IRON_NODE_ARRAY_LIT && !shaped) {
            Iron_Node *ta = ((Iron_ArrayLit *)mc->args[i])->type_ann;
            shaped = ta && ta->kind == IRON_NODE_TYPE_ANNOTATION &&
                     ((Iron_TypeAnnotation *)ta)->is_tuple;
        }
        if (pt && pt->kind != IRON_TYPE_ERROR && !type_mentions_generic(pt) &&
            (pt->kind == IRON_TYPE_PTR || pt->kind == IRON_TYPE_NULLABLE ||
             (pt->kind == IRON_TYPE_FUNC && pt->func.is_threadsafe) ||
             !arg_resolved || arg_resolved->kind == IRON_TYPE_ERROR ||
             /* `rc Cell()` typed before its instance existed */
             (arg_resolved->kind == IRON_TYPE_RC && arg_resolved->rc.inner &&
              arg_resolved->rc.inner->kind == IRON_TYPE_ERROR) ||
             (shaped && !types_assignable(pt, arg_resolved))))
            check_parameter_value(ctx, &mc->args[i], pt, mp);
        if (intr_coerce_view_arg(ctx, &mc->args[i], pt)) continue;
        Iron_Type *at = ((Iron_ExprNode *)mc->args[i])->resolved_type;
        if (!pt || !at || pt->kind == IRON_TYPE_ERROR || at->kind == IRON_TYPE_ERROR)
            continue;
        if (type_mentions_generic(pt)) continue;

        if (is_int_literal_narrowing(pt, at, mc->args[i])) {
            ((Iron_IntLit *)mc->args[i])->resolved_type = pt;
            continue;
        }
        if (literal_range_error(ctx, pt, at, mc->args[i])) continue;
        if (!types_assignable(pt, at)) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "argument %d type mismatch: expected '%s', got '%s'", i + 1,
                     iron_type_to_string(pt, ctx->arena),
                     iron_type_to_string(at, ctx->arena));
            emit_error(ctx, IRON_ERR_ARG_TYPE, mc->args[i]->span, msg,
                       conversion_hint(ctx, pt, at));
        }
    }
}

/* ── Generated-code forms (#455) ──────────────────────────────────────────
 * Code the compiler generates for a type that opted in (an interface
 * default body copied into an implementor, and later the reflection
 * expander's output) builds values of that type field by field, which the
 * language does not let a program do:
 *
 *   T.__fields(v1, ..., vn)   T built from its field values in declaration
 *                             order, without running any init (the
 *                             positional construction of an init-less
 *                             object, for any object);
 *   v.f = x                   on a local `var v: T` of the type the
 *                             generated method belongs to, even when f is
 *                             a `val` field (filling a value being built).
 *
 * A decoder builds a T as `var v = T()` when T has a zero-argument init
 * (its defaults are kept) and as `var v = T.__fields(<defaults>)`
 * otherwise, then assigns the fields it decodes. Everything is resolved
 * while compiling: the result is ordinary field stores. Elsewhere both
 * forms are errors (E0356 and E0265). */
static const char *const GENERATED_FIELDS_NAME = "__fields";

static bool generated_val_field_write(TypeCtx *ctx, Iron_FieldAccess *tfa,
                                      Iron_ObjectDecl *od) {
    if (!tfa || !tfa->is_generated || !od || !od->name || !ctx->current_method_type)
        return false;
    if (strcmp(od->name, ctx->current_method_type) != 0) return false;
    if (!tfa->object || tfa->object->kind != IRON_NODE_IDENT) return false;
    Iron_Ident *root = (Iron_Ident *)tfa->object;
    if (!root->name || strcmp(root->name, "self") == 0) return false;
    Iron_Symbol *sym = root->resolved_sym ? root->resolved_sym
                                          : iron_scope_lookup(ctx->current_scope, root->name);
    return sym && sym->sym_kind == IRON_SYM_VARIABLE;
}

/* `T.__fields(args)`: returns the type (Error after a report), or NULL
 * when the call is not that form. */
static Iron_ThreadSafetyCheck *thread_store(TypeCtx *ctx, Iron_Node *value) {
    Iron_ThreadSafetyCheck *check = ARENA_ALLOC(ctx->arena, Iron_ThreadSafetyCheck);
    if (!check) iron_oom_abort("thread-safety obligation");
    *check = (Iron_ThreadSafetyCheck){ .next = ctx->program->thread_checks, .value = value };
    ctx->program->thread_checks = check;
    return check;
}

/* A value stored into a field, checked against the field's type. The
 * expression in `slot` may be replaced by its address (section 6.4). */
static Iron_Type *check_field_value(TypeCtx *ctx, const char *owner, const Iron_Field *field,
                                    Iron_Node **slot, Iron_Type *expected,
                                    const char *destination) {
    Iron_ThreadSafetyCheck *previous = ctx->program->thread_checks;
    Iron_Node *original = *slot;
    Iron_Type *actual = check_expected(ctx, slot, expected, destination, false);
    Iron_Node *value = *slot;
    if (value && field && field->is_threadsafe) {
        Iron_ThreadSafetyCheck *c = ctx->program->thread_checks;
        while (c != previous && c->value != value && c->value != original) c = c->next;
        if (c == previous) c = thread_store(ctx, value);
        c->field = field;
        c->owner = owner;
    }
    return actual;
}

static Iron_Type *check_generated_fields_call(TypeCtx *ctx, Iron_MethodCallExpr *mc) {
    if (!mc->method || strcmp(mc->method, GENERATED_FIELDS_NAME) != 0) return NULL;
    if (!mc->object || mc->object->kind != IRON_NODE_IDENT) return NULL;
    Iron_Ident *tid = (Iron_Ident *)mc->object;
    Iron_Symbol *ts = tid->resolved_sym ? tid->resolved_sym
                    : (tid->name ? iron_scope_lookup(ctx->global_scope, tid->name) : NULL);
    if (!ts || ts->sym_kind != IRON_SYM_TYPE || !ts->type ||
        ts->type->kind != IRON_TYPE_OBJECT || !ts->type->object.decl)
        return NULL;
    Iron_ObjectDecl *od = ts->type->object.decl;
    if (!mc->is_generated) {
        emit_error(ctx, IRON_ERR_GENERATED_ONLY, mc->span,
                   "'__fields' is reserved for code the compiler generates",
                   "construct the object with its init, or derive the code from an "
                   "interface default body");
        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    if (od->generic_param_count > 0 || mc->arg_count != od->field_count) {
        char msg[256];
        snprintf(msg, sizeof(msg), "'%s.__fields' takes one value per field (%d), got %d",
                 od->name ? od->name : "?", od->field_count, mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    for (int i = 0; i < mc->arg_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type
                                              : resolve_type_annotation(ctx, f->type_ann))
                          : NULL;
        Iron_Type *at = check_field_value(ctx, od->name, f, &mc->args[i], ft, f->name);
        if (at && ft && at->kind != IRON_TYPE_ERROR && ft->kind != IRON_TYPE_ERROR &&
            !types_assignable(ft, at) && !is_int_literal_narrowing(ft, at, mc->args[i]) &&
            !literal_range_error(ctx, ft, at, mc->args[i])) {
            char msg[256];
            snprintf(msg, sizeof(msg), "field '%s' is '%s', got '%s'",
                     f->name ? f->name : "?", iron_type_to_string(ft, ctx->arena),
                     iron_type_to_string(at, ctx->arena));
            emit_error(ctx, IRON_ERR_ARG_TYPE, mc->args[i]->span, msg, NULL);
        }
        if (is_int_literal_narrowing(ft, at, mc->args[i]))
            ((Iron_IntLit *)mc->args[i])->resolved_type = ft;
    }
    mc->is_memberwise = true;
    tid->resolved_sym = ts;
    tid->resolved_type = ts->type;
    return ts->type;
}

/* A declaration of the prepended standard library. By its file when the
 * prepends carry `@file` markers; without them (a source path that cannot
 * be quoted in a marker) every prepended line is in the user's file, below
 * user_source_start_line. The standard library's static functions of its
 * generic objects (Box.new, Mutex.new, ...) are compiler builtins. */
static bool decl_in_stdlib_prelude(const Iron_Program *program, const Iron_Node *d) {
    int origin = iron_stdlib_origin_classify(d->span.filename);
    if (origin == 1) return true;
    if (origin == 0 && iron_source_marker_get(0)) return false;
    return program && program->user_source_start_line > 0 && d->span.line > 0 &&
           d->span.line < (uint32_t)program->user_source_start_line;
}

/* Argument check for a call that resolved to method `md`.
 * via_type: the call names the type (`T.m(...)`). Lowering then treats
 * `T.m(x, ...)` as `x.m(...)` when the argument count covers the receiver
 * and the first argument has type T; otherwise it synthesizes a receiver
 * (the stdlib module convention, `Math.sqrt(x)`). The check mirrors that. */
static void check_method_call_args(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                   Iron_MethodDecl *md, bool via_type) {
    if (md->is_array_extension) return;
    if (md->is_static && !via_type) {
        /* `v.f()` on a static function: there is no receiver to pass. */
        char msg[256], help[256];
        snprintf(msg, sizeof(msg), "'%s' is a static function of '%s', not a method",
                 md->method_name ? md->method_name : "?", md->type_name ? md->type_name : "?");
        snprintf(help, sizeof(help), "call it on the type: `%s.%s(...)`",
                 md->type_name ? md->type_name : "T", md->method_name ? md->method_name : "f");
        emit_error(ctx, IRON_ERR_STATIC_ON_VALUE, mc->span, msg, help);
    }
    bool args_include_receiver = false;
    if (via_type && iron_method_recv_count(md) == 1 && mc->arg_count == md->param_count &&
        mc->arg_count > 0 && mc->args[0] && md->params[0] &&
        md->params[0]->kind == IRON_NODE_PARAM) {
        Iron_Type *self_t = resolve_type_annotation(
            ctx, ((Iron_Param *)md->params[0])->type_ann);
        Iron_Type *a0 = ((Iron_ExprNode *)mc->args[0])->resolved_type;
        args_include_receiver = self_t && a0 && iron_type_equals(self_t, a0);
    }
    /* `T.m()` on a method of a program's own type: the call has no value
     * for `self`, and the method used to run on an uninitialized one. The
     * standard library's namespace objects (`Math.sqrt(x)`) keep the
     * module convention. */
    if (via_type && iron_method_recv_count(md) == 1 && !args_include_receiver &&
        !md->is_init && !md->is_iface_default &&
        iron_stdlib_origin_classify(md->span.filename) == 0) {
        char msg[256], help[320];
        snprintf(msg, sizeof(msg), "'%s' is a method of '%s' and needs a value to call it on",
                 md->method_name ? md->method_name : "?", md->type_name ? md->type_name : "?");
        snprintf(help, sizeof(help),
                 "call it on a value (`x.%s(...)`), or declare it `static func %s` "
                 "if it does not use `self`",
                 md->method_name ? md->method_name : "m", md->method_name ? md->method_name : "m");
        emit_error(ctx, IRON_ERR_METHOD_ON_TYPE, mc->span, msg, help);
        return;
    }
    if (md->generic_param_count > 0) return;
    int first = (iron_method_recv_count(md) == 1 && !args_include_receiver) ? 1 : 0;
    check_call_params(ctx, mc, md->params, md->param_count, first,
                      md->type_name, md->method_name);
}

static bool type_ann_mentions_self(Iron_Node *n) {
    return iron_type_ann_mentions_self(n);
}

/* A call through a value of interface type dispatches on the object the
 * value holds. A static function has no receiver to dispatch on, and a
 * method taking `Self` would accept any implementor where the one held
 * expects its own type. Both are callable on a concrete type or a type
 * parameter constrained by the interface. Returns false after reporting. */
static bool check_iface_value_call(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                   Iron_InterfaceDecl *iface, Iron_FuncDecl *fd) {
    const char *in = iface && iface->name ? iface->name : "?";
    char msg[320], help[320];
    bool via_name = mc->object && mc->object->kind == IRON_NODE_IDENT &&
                    ((Iron_Ident *)mc->object)->resolved_sym &&
                    ((Iron_Ident *)mc->object)->resolved_sym->sym_kind == IRON_SYM_INTERFACE;
    if (fd->is_static) {
        snprintf(msg, sizeof(msg),
                 via_name ? "'%s' is a static function of interface '%s': an interface "
                            "has no implementation of it to call"
                          : "'%s' is a static function of interface '%s' and cannot be "
                            "called through an interface value", fd->name, in);
        snprintf(help, sizeof(help),
                 "call it on a type: `T.%s(...)` with a concrete type, or a type "
                 "parameter `[T: %s]`", fd->name, in);
        emit_error(ctx, IRON_ERR_IFACE_VALUE_CALL, mc->span, msg, help);
        return false;
    }
    if (iron_iface_sig_dispatchable(fd)) return true;
    for (int i = 0; i < fd->param_count; i++) {
        Iron_Param *pp = (Iron_Param *)fd->params[i];
        if (!pp || !type_ann_mentions_self(pp->type_ann)) continue;
        snprintf(msg, sizeof(msg),
                 "'%s.%s' takes a parameter of type Self and cannot be called "
                 "through an interface value", in, fd->name);
        snprintf(help, sizeof(help),
                 "the value may hold any implementor of '%s'; call it on a concrete "
                 "type, or in a generic function `[T: %s]`", in, in);
        emit_error(ctx, IRON_ERR_IFACE_VALUE_CALL, mc->span, msg, help);
        return false;
    }
    snprintf(msg, sizeof(msg),
             "'%s.%s' returns a type built from Self and cannot be called "
             "through an interface value", in, fd->name);
    snprintf(help, sizeof(help),
             "only a plain `-> Self` result is converted to the interface; call it "
             "on a concrete type, or in a generic function `[T: %s]`", in);
    emit_error(ctx, IRON_ERR_IFACE_VALUE_CALL, mc->span, msg, help);
    return false;
}

/* `T.f(args)` in a generic function or method, where T is one of its type
 * parameters: f must be a static function of T's constraint (#455). The
 * template itself is not type checked (its instances are, with T replaced
 * by the concrete type, which is where the arguments and result are
 * checked), so this is a syntactic walk over the template body: without
 * it, any type argument that happened to have a static `f` would do. */
typedef struct {
    TypeCtx    *ctx;
    Iron_Node **gps;
    int         ngp;
} TplStaticCtx;

static bool tpl_static_visit(Iron_Visitor *v, Iron_Node *node) {
    TplStaticCtx *tc = (TplStaticCtx *)v->ctx;
    if (!node || node->kind != IRON_NODE_METHOD_CALL) return true;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
    if (!mc->object || mc->object->kind != IRON_NODE_IDENT || !mc->method) return true;
    const char *tp_name = ((Iron_Ident *)mc->object)->name;
    if (!tp_name) return true;
    Iron_Ident *gp = NULL;
    for (int i = 0; i < tc->ngp; i++) {
        Iron_Ident *g = (Iron_Ident *)tc->gps[i];
        if (g && g->kind == IRON_NODE_IDENT && g->name && strcmp(g->name, tp_name) == 0) {
            gp = g;
            break;
        }
    }
    if (!gp) return true;
    const char *cname = gp->constraint_name;
    Iron_InterfaceDecl *iface = NULL;
    if (cname) {
        Iron_Symbol *cs = iron_scope_lookup(tc->ctx->global_scope, cname);
        if (cs && cs->sym_kind == IRON_SYM_INTERFACE && cs->decl_node &&
            cs->decl_node->kind == IRON_NODE_INTERFACE_DECL)
            iface = (Iron_InterfaceDecl *)cs->decl_node;
        else
            return true;   /* an unknown name is E0202 at the bound (check_interface_names) */
    }
    Iron_FuncDecl *sig = NULL;
    for (int i = 0; iface && i < iface->method_count; i++) {
        Iron_Node *n = iface->method_sigs[i];
        if (!n || n->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)n;
        if (fd->name && strcmp(fd->name, mc->method) == 0) { sig = fd; break; }
    }
    if (sig && sig->is_static) return true;
    char msg[320], help[320];
    if (!cname) {
        snprintf(msg, sizeof(msg),
                 "type parameter '%s' has no constraint, so it has no static function '%s'",
                 tp_name, mc->method);
        snprintf(help, sizeof(help),
                 "constrain it with an interface that declares `static func %s`: `[%s: I]`",
                 mc->method, tp_name);
    } else if (sig) {
        snprintf(msg, sizeof(msg),
                 "'%s.%s' is a method, not a static function: call it on a value of type '%s'",
                 cname, mc->method, tp_name);
        snprintf(help, sizeof(help), "write `x.%s(...)` with `x: %s`", mc->method, tp_name);
    } else {
        snprintf(msg, sizeof(msg),
                 "constraint '%s' of type parameter '%s' declares no static function '%s'",
                 cname, tp_name, mc->method);
        snprintf(help, sizeof(help), "add `static func %s(...)` to interface '%s'",
                 mc->method, cname);
    }
    emit_error(tc->ctx, IRON_ERR_CONSTRAINT_NO_STATIC, mc->span, msg, help);
    return true;
}

static void check_template_static_calls(TypeCtx *ctx, Iron_Node **gps, int ngp,
                                        Iron_Node *body) {
    if (!body || ngp <= 0 || !gps) return;
    TplStaticCtx tc = { ctx, gps, ngp };
    Iron_Visitor vis = { .ctx = &tc, .visit_node = tpl_static_visit, .post_visit = NULL };
    iron_ast_walk(body, &vis);
}

/* Argument check for a call dispatched through interface signature `fd`
 * (interface signatures carry no receiver parameter). */
static void check_iface_call_args(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                  Iron_InterfaceDecl *iface, Iron_FuncDecl *fd) {
    if (fd->generic_param_count > 0) return;
    check_call_params(ctx, mc, fd->params, fd->param_count, 0,
                      iface ? iface->name : NULL, fd->name);
}


/* ── Compiler intrinsics (analyzer/intrinsics.h) ─────────────────────────────
 * Methods of the built-in types with no Iron declaration: integer bit
 * operations, wide and overflow-aware arithmetic, bit casts, Hint.likely,
 * views and StringBuilder. check_intrinsic_static handles the ones called
 * on a type (`Float.from_bits(u)`), check_intrinsic_method the ones called
 * on a value. Both type-check the arguments against the intrinsic's
 * parameters (an integer literal takes the parameter's type), record the
 * intrinsic on the call and return its result type, or return NULL when
 * the call is not an intrinsic. */

static bool intr_is_scalar(const Iron_Type *t) {
    return t && (is_integer_kind(t) || iron_type_is_float(t) || t->kind == IRON_TYPE_BOOL);
}

static bool intr_is_signed(const Iron_Type *t) {
    switch ((int)(t ? t->kind : IRON_TYPE_ERROR)) {
        case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
            return true;
        default:
            return false;
    }
}

/* The unsigned integer type of t's width (Int and Int64 -> UInt / UInt64,
 * Float -> UInt64, Float32 -> UInt32). */
static Iron_Type *intr_unsigned_of(const Iron_Type *t) {
    switch ((int)(t ? t->kind : IRON_TYPE_ERROR)) {
        case IRON_TYPE_INT:     return iron_type_make_primitive(IRON_TYPE_UINT);
        case IRON_TYPE_INT8:    return iron_type_make_primitive(IRON_TYPE_UINT8);
        case IRON_TYPE_INT16:   return iron_type_make_primitive(IRON_TYPE_UINT16);
        case IRON_TYPE_INT32:   return iron_type_make_primitive(IRON_TYPE_UINT32);
        case IRON_TYPE_INT64:   return iron_type_make_primitive(IRON_TYPE_UINT64);
        case IRON_TYPE_FLOAT:
        case IRON_TYPE_FLOAT64: return iron_type_make_primitive(IRON_TYPE_UINT64);
        case IRON_TYPE_FLOAT32: return iron_type_make_primitive(IRON_TYPE_UINT32);
        default:                return (Iron_Type *)t;
    }
}

/* The primitive type a type name spells, or NULL. */
static Iron_Type *intr_primitive_named(const char *name) {
    static const struct { const char *n; Iron_TypeKind k; } prims[] = {
        { "Int", IRON_TYPE_INT }, { "Int8", IRON_TYPE_INT8 }, { "Int16", IRON_TYPE_INT16 },
        { "Int32", IRON_TYPE_INT32 }, { "Int64", IRON_TYPE_INT64 },
        { "UInt", IRON_TYPE_UINT }, { "UInt8", IRON_TYPE_UINT8 }, { "UInt16", IRON_TYPE_UINT16 },
        { "UInt32", IRON_TYPE_UINT32 }, { "UInt64", IRON_TYPE_UINT64 },
        { "Float", IRON_TYPE_FLOAT }, { "Float32", IRON_TYPE_FLOAT32 },
        { "Float64", IRON_TYPE_FLOAT64 },
    };
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(prims) / sizeof(prims[0]); i++)
        if (strcmp(prims[i].n, name) == 0) return iron_type_make_primitive(prims[i].k);
    return NULL;
}

static bool intr_is_string_builder(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "StringBuilder") == 0;
}

static Iron_Type *intr_error(Iron_MethodCallExpr *mc) {
    Iron_Type *e = iron_type_make_primitive(IRON_TYPE_ERROR);
    mc->resolved_type = e;
    return e;
}

/* The argument count must be `n`; checks the arguments either way. */
static bool intr_argc(TypeCtx *ctx, Iron_MethodCallExpr *mc, int n,
                      const Iron_IntrinsicInfo *info) {
    if (mc->arg_count == n) return true;
    char msg[256];
    snprintf(msg, sizeof(msg), "'%s' expects %d argument(s), got %d",
             mc->method ? mc->method : "?", n, mc->arg_count);
    emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, info ? info->signature : NULL);
    for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
    return false;
}

/* A call argument whose parameter is a view: a String (for Bytes), a list
 * or fixed array of the element type, or a ViewMut (for a View) is lent
 * as a view, as lists are lent to list parameters. The argument node is
 * replaced by the explicit `.bytes()` / `.view()` / `.as_view()` call so
 * the view rules and the lowering see it. Returns true when it did. */
static bool intr_coerce_view_arg(TypeCtx *ctx, Iron_Node **slot, Iron_Type *param_t) {
    if (!slot || !*slot || !param_t || param_t->kind != IRON_TYPE_VIEW) return false;
    Iron_Type *at = ((Iron_ExprNode *)*slot)->resolved_type;
    if (!at) at = check_expr(ctx, *slot);
    if (!at) return false;
    Iron_Intrinsic id = IRON_INTR_NONE;
    const char *method = NULL;
    if (at->kind == IRON_TYPE_STRING && iron_type_is_bytes(param_t)) {
        id = IRON_INTR_STRING_BYTES; method = "bytes";
    } else if (at->kind == IRON_TYPE_ARRAY && at->array.elem &&
               iron_type_equals(at->array.elem, param_t->view.elem)) {
        if (param_t->view.is_mut) return false;   /* write access is spelled .view_mut() */
        id = IRON_INTR_LIST_VIEW; method = "view";
    } else if (at->kind == IRON_TYPE_VIEW && at->view.is_mut && !param_t->view.is_mut &&
               iron_type_equals(at->view.elem, param_t->view.elem)) {
        id = IRON_INTR_VIEW_AS_READ; method = "as_view";
    } else {
        return false;
    }
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)iron_arena_alloc(
        ctx->arena, sizeof(Iron_MethodCallExpr), _Alignof(Iron_MethodCallExpr));
    if (!mc) iron_oom_abort("typecheck.c:intr_coerce_view_arg");
    memset(mc, 0, sizeof *mc);
    mc->kind = IRON_NODE_METHOD_CALL;
    mc->span = (*slot)->span;
    mc->object = *slot;
    mc->method = method;
    mc->intrinsic = (uint16_t)id;
    mc->resolved_type = iron_type_make_view(ctx->arena,
        at->kind == IRON_TYPE_STRING ? iron_type_make_primitive(IRON_TYPE_UINT8)
        : at->kind == IRON_TYPE_ARRAY ? at->array.elem : at->view.elem, false);
    *slot = (Iron_Node *)mc;
    return true;
}

/* Argument `i` against parameter type `pt`: an integer literal takes pt,
 * a view parameter lends a String / list, anything else must be
 * assignable. Returns the argument's type. */
static Iron_Type *intr_arg(TypeCtx *ctx, Iron_MethodCallExpr *mc, int i, Iron_Type *pt) {
    Iron_Node *a = mc->args[i];
    Iron_Type *at = ((Iron_ExprNode *)a)->resolved_type;
    if (!at || (pt && pt->kind == IRON_TYPE_FUNC && pt->func.is_threadsafe))
        at = check_expected(ctx, &mc->args[i], pt, "the parameter", true);
    a = mc->args[i];
    if (!at || at->kind == IRON_TYPE_ERROR || !pt || pt->kind == IRON_TYPE_ERROR) return at;
    if (intr_coerce_view_arg(ctx, &mc->args[i], pt))
        return ((Iron_ExprNode *)mc->args[i])->resolved_type;
    if (is_int_literal_narrowing(pt, at, a)) {
        ((Iron_ExprNode *)a)->resolved_type = pt;
        return pt;
    }
    if (literal_range_error(ctx, pt, at, a)) return pt;
    if (!types_assignable(pt, at)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "argument %d of '%s' type mismatch: expected '%s', got '%s'",
                 i + 1, mc->method ? mc->method : "?",
                 iron_type_to_string(pt, ctx->arena), iron_type_to_string(at, ctx->arena));
        emit_error(ctx, IRON_ERR_ARG_TYPE, a->span, msg, conversion_hint(ctx, pt, at));
    }
    return at;
}

static Iron_Type *intr_tuple2(TypeCtx *ctx, Iron_Type *a, Iron_Type *b) {
    Iron_Type *elems[2] = { a, b };
    Iron_Type *t = iron_type_make_tuple(ctx->arena, elems, 2);
    return t ? t : iron_type_make_primitive(IRON_TYPE_ERROR);
}

static Iron_Type *intr_finish(Iron_MethodCallExpr *mc, Iron_Intrinsic id, Iron_Type *t) {
    mc->intrinsic = (uint16_t)id;
    mc->resolved_type = t;
    return t;
}

/* `T.f(...)` on a type name: Float.from_bits(u), Int64.from_bits(u),
 * Hint.likely(c), String.from_utf8(b), StringBuilder.new() /
 * with_capacity(n). NULL when the call is not one of them. */
static Iron_Type *simd_written_type_ident(Iron_Node *n);
static Iron_Type *check_intrinsic_static(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                         const char *type_name) {
    if (!type_name || !mc->method) return NULL;
    /* A binding of that name shadows the type. */
    Iron_Symbol *local = tc_lookup(ctx, type_name);
    if (local && local->sym_kind != IRON_SYM_TYPE) return NULL;
    /* `Simd[UInt8, 64].load(v, 0)`, read by simd_written_type. */
    Iron_Type *vector = !local && (type_name[0] == 'S' || type_name[0] == 'M')
        ? simd_written_type_ident(mc->object) : NULL;
    if (vector) {
        const Iron_IntrinsicInfo *op = iron_intrinsic_find(mc->method,
            vector->simd.mask ? IRON_INTR_RECV_MASK : IRON_INTR_RECV_VECTOR, true);
        if (!op) {
            emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, "unknown SIMD constructor", NULL);
            return intr_error(mc);
        }
        if (op->id == IRON_INTR_SIMD_FROM_ARRAY || op->id == IRON_INTR_SIMD_FROM_BITS || op->id == IRON_INTR_SIMD_FROM_LANES) {
            Iron_Type *u64 = iron_type_make_primitive(IRON_TYPE_UINT64);
            int argc = op->id == IRON_INTR_SIMD_FROM_LANES ? (int)vector->simd.lanes : 1;
            if (op->id == IRON_INTR_SIMD_FROM_LANES && argc != mc->arg_count) {
                emit_error(ctx, IRON_ERR_SIMD_LANE_COUNT, mc->span, "lane literal count must match the vector width", NULL);
                return intr_error(mc);
            }
            if (!intr_argc(ctx, mc, argc, op)) return intr_error(mc);
            Iron_Type *arg = op->id == IRON_INTR_SIMD_FROM_ARRAY
                ? iron_type_make_array(ctx->arena, vector->simd.elem, vector->simd.lanes, false)
                : op->id == IRON_INTR_SIMD_FROM_BITS
                ? (vector->simd.lanes == 128 ? intr_tuple2(ctx, u64, u64) : u64)
                : vector->simd.elem;
            for (int i = 0; i < argc; i++) intr_arg(ctx, mc, i, arg);
            return intr_finish(mc, op->id, vector);
        }
        int argc = op->id == IRON_INTR_SIMD_LOAD_OR ? 3 : op->id == IRON_INTR_SIMD_LOAD ? 2 :
                   op->id == IRON_INTR_SIMD_SPLAT ? 1 : 0;
        if (!intr_argc(ctx, mc, argc, op)) return intr_error(mc);
        if (argc == 1) intr_arg(ctx, mc, 0, vector->simd.elem);
        if (argc >= 2) {
            intr_arg(ctx, mc, 0, iron_type_make_view(ctx->arena, vector->simd.elem, false));
            intr_arg(ctx, mc, 1, iron_type_make_primitive(IRON_TYPE_INT));
            if (argc == 3) intr_arg(ctx, mc, 2, vector->simd.elem);
        }
        return intr_finish(mc, op->id, vector);
    }
    Iron_Type *prim = intr_primitive_named(type_name);
    unsigned recv = 0;
    if (prim && iron_type_is_float(prim)) recv = IRON_INTR_RECV_FLOAT;
    else if (prim && intr_is_signed(prim)) recv = IRON_INTR_RECV_SIGNED | IRON_INTR_RECV_INT;
    else if (prim) recv = IRON_INTR_RECV_INT;
    else if (!strcmp(type_name, "Simd")) recv = IRON_INTR_RECV_SIMD_NS;
    else if (!strcmp(type_name, "Target")) recv = IRON_INTR_RECV_TARGET;
    else if (strcmp(type_name, "Hint") == 0) recv = IRON_INTR_RECV_HINT;
    else if (strcmp(type_name, "String") == 0) recv = IRON_INTR_RECV_STRING;
    else if (strcmp(type_name, "StringBuilder") == 0) recv = IRON_INTR_RECV_SB;
    if (!recv) return NULL;
    const Iron_IntrinsicInfo *info = iron_intrinsic_find(mc->method, recv, true);
    if (!info) return NULL;
    Iron_Type *bool_t = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    switch ((int)info->id) {
        case IRON_INTR_FROM_BITS:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, intr_unsigned_of(prim));
            return intr_finish(mc, info->id, prim);
        case IRON_INTR_HINT_PREFETCH: {
            if (!intr_argc(ctx, mc, 2, info)) return intr_error(mc);
            Iron_Type *view = check_expr(ctx, mc->args[0]);
            if (!view || view->kind != IRON_TYPE_VIEW)
                emit_error(ctx, IRON_ERR_ARG_TYPE, mc->args[0]->span,
                           "prefetch expects a view", "use bytes(), view() or view_mut()");
            intr_arg(ctx, mc, 1, int_t);
            return intr_finish(mc, info->id, iron_type_make_primitive(IRON_TYPE_VOID));
        }
        case IRON_INTR_SIMD_CLMUL: {
            if (!intr_argc(ctx, mc, 2, info)) return intr_error(mc);
            Iron_Type *u64 = iron_type_make_primitive(IRON_TYPE_UINT64);
            intr_arg(ctx, mc, 0, u64); intr_arg(ctx, mc, 1, u64);
            return intr_finish(mc, info->id, intr_tuple2(ctx, u64, u64));
        }
        case IRON_INTR_SIMD_SHUFFLE: case IRON_INTR_SIMD_CONCAT: {
            bool shuffle = info->id == IRON_INTR_SIMD_SHUFFLE;
            if (!intr_argc(ctx, mc, shuffle ? 3 : 2, info)) return intr_error(mc);
            Iron_Type *v = check_expr(ctx, mc->args[0]);
            if (!v || v->kind != IRON_TYPE_SIMD || v->simd.mask) {
                emit_error(ctx, IRON_ERR_ARG_TYPE, mc->span, "operation requires two vectors of the same type", NULL);
                return intr_error(mc);
            }
            intr_arg(ctx, mc, 1, v);
            int n = 2 * (int)v->simd.lanes;
            if (shuffle) {
                Iron_ArrayLit *indices = mc->args[2]->kind == IRON_NODE_ARRAY_LIT ? (Iron_ArrayLit *)mc->args[2] : NULL;
                if (!indices) {
                    emit_error(ctx, IRON_ERR_SIMD_SHUFFLE, mc->span, "shuffle requires a literal list of constant indices", NULL);
                    return intr_error(mc);
                }
                for (int i = 0; i < indices->element_count; i++) {
                    long long index;
                    if (!size_constant(ctx, indices->elements[i], &index) || index < 0 || index >= n) {
                        emit_error(ctx, IRON_ERR_SIMD_SHUFFLE, indices->elements[i]->span,
                                   "shuffle index must be a constant inside the concatenated inputs", NULL);
                        return intr_error(mc);
                    }
                }
                n = indices->element_count;
                intr_arg(ctx, mc, 2, iron_type_make_array(ctx->arena, int_t, n, false));
            }
            Iron_Type *result = iron_type_make_simd(ctx->arena, v->simd.elem, n, false);
            if (!result) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, "result has an unsupported vector width", NULL);
                return intr_error(mc);
            }
            return intr_finish(mc, info->id, result);
        }
        case IRON_INTR_TARGET_HAS:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, int_t);
            return intr_finish(mc, info->id, bool_t);
        case IRON_INTR_HINT_LIKELY:
        case IRON_INTR_HINT_UNLIKELY:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, bool_t);
            return intr_finish(mc, info->id, bool_t);
        case IRON_INTR_STRING_FROM_UTF8: {
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            Iron_Type *bytes_t = iron_type_make_view(ctx->arena,
                iron_type_make_primitive(IRON_TYPE_UINT8), false);
            intr_arg(ctx, mc, 0, bytes_t);
            Iron_Type *r = iron_type_make_nullable(ctx->arena,
                iron_type_make_primitive(IRON_TYPE_STRING));
            return intr_finish(mc, info->id, r ? r : iron_type_make_primitive(IRON_TYPE_ERROR));
        }
        case IRON_INTR_SB_NEW:
        case IRON_INTR_SB_WITH_CAPACITY: {
            int want = info->id == IRON_INTR_SB_NEW ? 0 : 1;
            if (!intr_argc(ctx, mc, want, info)) return intr_error(mc);
            if (want) intr_arg(ctx, mc, 0, int_t);
            Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, "StringBuilder");
            Iron_Type *t = sym && sym->type ? sym->type : iron_type_make_primitive(IRON_TYPE_ERROR);
            return intr_finish(mc, info->id, t);
        }
        default:
            return NULL;
    }
}

/* `x.f(...)` on a value of a built-in type. `recv_t` is the receiver's
 * type (pointers already dereferenced). NULL when the call is not an
 * intrinsic, so the ordinary method lookup reports what it reports. */
static Iron_Type *check_intrinsic_method(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                         Iron_Type *recv_t) {
    if (!recv_t || !mc->method) return NULL;
    unsigned recv = 0;
    if (recv_t->kind == IRON_TYPE_SIMD) {
        const Iron_IntrinsicInfo *op = iron_intrinsic_find(mc->method,
            recv_t->simd.mask ? IRON_INTR_RECV_MASK : IRON_INTR_RECV_VECTOR, false);
        if (!op) {
            emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, "unknown SIMD method", NULL);
            return intr_error(mc);
        }
        Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
        Iron_Type *result = recv_t;
        int argc = op->id == IRON_INTR_SIMD_WITH || op->id == IRON_INTR_SIMD_STORE ||
                   op->id == IRON_INTR_SIMD_SELECT ? 2 :
                   op->id == IRON_INTR_SIMD_LOOKUP || op->id == IRON_INTR_SIMD_ADD_SAT ||
                   op->id == IRON_INTR_SIMD_SUB_SAT ? 1 : 0;
        if (op->id == IRON_INTR_SIMD_MIN || op->id == IRON_INTR_SIMD_MAX) argc = 1;
        if (op->id == IRON_INTR_SIMD_BLEND || op->id == IRON_INTR_SIMD_PREV) argc = 2;
        bool conversion = op->id == IRON_INTR_SIMD_CONVERT || op->id == IRON_INTR_SIMD_BITCAST || op->id == IRON_INTR_SIMD_NARROW_SAT;
        if (mc->generic_arg_count != (int)conversion) {
            emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, "wrong number of vector type arguments", NULL);
            return intr_error(mc);
        }
        if (!intr_argc(ctx, mc, argc, op)) return intr_error(mc);
        switch ((int)op->id) {
            case IRON_INTR_SIMD_BITS:
                result = iron_type_make_primitive(IRON_TYPE_UINT64);
                if (recv_t->simd.lanes == 128) result = intr_tuple2(ctx, result, result);
                break;
            case IRON_INTR_SIMD_MIN: case IRON_INTR_SIMD_MAX:
                intr_arg(ctx, mc, 0, recv_t); break;
            case IRON_INTR_SIMD_BLEND:
                intr_arg(ctx, mc, 0, recv_t);
                intr_arg(ctx, mc, 1, iron_type_make_simd(ctx->arena, recv_t->simd.elem, recv_t->simd.lanes, true));
                break;
            case IRON_INTR_SIMD_TO_ARRAY:
                result = iron_type_make_array(ctx->arena, recv_t->simd.elem, recv_t->simd.lanes, false);
                break;
            case IRON_INTR_SIMD_PREV: {
                long long count;
                intr_arg(ctx, mc, 0, int_t); intr_arg(ctx, mc, 1, recv_t);
                if (!size_constant(ctx, mc->args[0], &count) || count < 0 || count > recv_t->simd.lanes) {
                    emit_error(ctx, IRON_ERR_INDEX_OUT_OF_BOUNDS, mc->span, "prev needs a constant from zero through the lane count", NULL);
                    return intr_error(mc);
                }
                break;
            }
            case IRON_INTR_SIMD_LOW: case IRON_INTR_SIMD_HIGH:
                result = iron_type_make_simd(ctx->arena, recv_t->simd.elem, recv_t->simd.lanes / 2, false);
                if (!result) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, "half of this vector is smaller than a supported vector", NULL);
                    return intr_error(mc);
                }
                break;
            case IRON_INTR_SIMD_REDUCE_AND: case IRON_INTR_SIMD_REDUCE_OR: case IRON_INTR_SIMD_REDUCE_XOR:
                if (!iron_type_is_integer(recv_t->simd.elem)) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, "bitwise reductions require integer lanes", NULL);
                    return intr_error(mc);
                }
                /* fall through */
            case IRON_INTR_SIMD_REDUCE_ADD: case IRON_INTR_SIMD_REDUCE_MIN: case IRON_INTR_SIMD_REDUCE_MAX:
                result = recv_t->simd.elem; break;
            case IRON_INTR_SIMD_CONVERT: case IRON_INTR_SIMD_BITCAST: case IRON_INTR_SIMD_NARROW_SAT: {
                result = resolve_type_annotation(ctx, mc->generic_args[0]);
                bool ok = result && result->kind == IRON_TYPE_SIMD && !result->simd.mask;
                if (ok) {
                    unsigned src = iron_simd_lane_bits(recv_t->simd.elem->kind), dst = iron_simd_lane_bits(result->simd.elem->kind);
                    ok = op->id == IRON_INTR_SIMD_BITCAST ? src * recv_t->simd.lanes == dst * result->simd.lanes :
                        recv_t->simd.lanes == result->simd.lanes;
                    if (op->id == IRON_INTR_SIMD_NARROW_SAT)
                        ok = ok && iron_type_is_integer(recv_t->simd.elem) && iron_type_is_integer(result->simd.elem) && dst <= src;
                }
                if (!ok) {
                    emit_error(ctx, IRON_ERR_SIMD_CONVERT, mc->span, "incompatible SIMD conversion shape or lane type", NULL);
                    return intr_error(mc);
                }
                break;
            }
            case IRON_INTR_SIMD_COUNT: result = int_t; break;
            case IRON_INTR_SIMD_ANY: case IRON_INTR_SIMD_ALL: case IRON_INTR_SIMD_NONE:
                result = iron_type_make_primitive(IRON_TYPE_BOOL); break;
            case IRON_INTR_SIMD_WITH:
                intr_arg(ctx, mc, 0, int_t); intr_arg(ctx, mc, 1, recv_t->simd.elem); break;
            case IRON_INTR_SIMD_STORE:
                intr_arg(ctx, mc, 0, iron_type_make_view(ctx->arena, recv_t->simd.elem, true));
                intr_arg(ctx, mc, 1, int_t);
                result = iron_type_make_primitive(IRON_TYPE_VOID); break;
            case IRON_INTR_SIMD_LOOKUP:
                result = check_expr(ctx, mc->args[0]);
                if (recv_t->simd.elem->kind != IRON_TYPE_UINT8 || recv_t->simd.lanes != 16 ||
                    !result || result->kind != IRON_TYPE_SIMD || result->simd.mask ||
                    result->simd.elem->kind != IRON_TYPE_UINT8) {
                    emit_error(ctx, IRON_ERR_ARG_TYPE, mc->span,
                               "lookup requires a Simd[UInt8, 16] table and unsigned byte vector indices", NULL);
                    return intr_error(mc);
                }
                /* x86 baseline lacks SSSE3. A multiversion entry point also
                 * has native clones, so diagnose only unspecialized bodies. */
                if (ctx->program && (ctx->program->simd_off ||
                    (!ctx->target_features && ctx->program->target_arch &&
                     !strcmp(ctx->program->target_arch, "x86_64") &&
                     ((ctx->program->target_cpu && !strcmp(ctx->program->target_cpu, "x86-64")) ||
                      (!ctx->program->target_cpu && ctx->program->target_os &&
                       strcmp(ctx->program->target_os, "macos")))))) {
                    emit_warning(ctx, IRON_WARN_SIMD_EMULATED, mc->span,
                                 "byte table lookup uses scalar emulation for this target",
                                 ctx->program->simd_off ? "use --simd=dispatch for hardware lookup" :
                                 "add //iron:multiversion=x86-64-v2 above the kernel");
                }
                break;
            case IRON_INTR_SIMD_SELECT:
                result = iron_type_make_simd(ctx->arena, recv_t->simd.elem, recv_t->simd.lanes, false);
                intr_arg(ctx, mc, 0, result); intr_arg(ctx, mc, 1, result); break;
            case IRON_INTR_SIMD_ADD_SAT: case IRON_INTR_SIMD_SUB_SAT:
                intr_arg(ctx, mc, 0, recv_t);
                if (!iron_type_is_integer(recv_t->simd.elem))
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, "saturation requires integer lanes", NULL);
                break;
        }
        return intr_finish(mc, op->id, result);
    }
    if (is_integer_kind(recv_t))
        recv = IRON_INTR_RECV_INT | (intr_is_signed(recv_t) ? IRON_INTR_RECV_SIGNED : 0);
    else if (iron_type_is_float(recv_t)) recv = IRON_INTR_RECV_FLOAT;
    else if (recv_t->kind == IRON_TYPE_STRING) recv = IRON_INTR_RECV_STRING;
    else if (recv_t->kind == IRON_TYPE_ARRAY) recv = IRON_INTR_RECV_LIST;
    else if (recv_t->kind == IRON_TYPE_VIEW)
        recv = IRON_INTR_RECV_VIEW |
               (recv_t->view.is_mut ? IRON_INTR_RECV_VIEW_MUT : 0) |
               (recv_t->view.elem && recv_t->view.elem->kind == IRON_TYPE_UINT8
                    ? IRON_INTR_RECV_BYTES : 0);
    else if (intr_is_string_builder(recv_t)) recv = IRON_INTR_RECV_SB;
    if (!recv) return NULL;
    const Iron_IntrinsicInfo *info = iron_intrinsic_find(mc->method, recv, false);
    if (!info) {
        /* `v.foo()` on a view: views have no other methods. */
        if (recv_t->kind == IRON_TYPE_VIEW) {
            char msg[256];
            snprintf(msg, sizeof(msg), "'%s' has no method '%s'",
                     iron_type_to_string(recv_t, ctx->arena), mc->method);
            emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                       recv_t->view.is_mut
                           ? "ViewMut methods: len, slice, index_of, starts_with, ends_with, "
                             "equals, to_list, fill, copy_from, as_view"
                           : "View methods: len, slice, index_of, starts_with, ends_with, "
                             "equals, to_list (Bytes also: to_string, load_u64_le_or)");
            for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
            return intr_error(mc);
        }
        return NULL;
    }
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_t = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *void_t = iron_type_make_primitive(IRON_TYPE_VOID);
    Iron_Type *u8_t = iron_type_make_primitive(IRON_TYPE_UINT8);
    Iron_Type *elem = recv_t->kind == IRON_TYPE_ARRAY ? recv_t->array.elem
                    : recv_t->kind == IRON_TYPE_VIEW ? recv_t->view.elem : NULL;
    switch ((int)info->id) {
        case IRON_INTR_VIEW_BLOCKS: {
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            if (ctx->for_iterable != (Iron_Node *)mc) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span,
                           "blocks is only available as the iterable of a for loop", NULL);
                return intr_error(mc);
            }
            Iron_Type *v = mc->generic_arg_count == 1
                ? resolve_type_annotation(ctx, mc->generic_args[0]) : NULL;
            if (!v || v->kind != IRON_TYPE_SIMD || v->simd.mask ||
                !iron_type_equals(v->simd.elem, elem)) {
                emit_error(ctx, IRON_ERR_ARG_TYPE, mc->span,
                           "blocks requires a vector type with the same element type as its view",
                           "for example, for block in bytes.blocks[Simd[UInt8, 64]](0)");
                return intr_error(mc);
            }
            intr_arg(ctx, mc, 0, elem);
            return intr_finish(mc, info->id, v);
        }
        /* ── integers ── */
        case IRON_INTR_LEADING_ZEROS:
        case IRON_INTR_TRAILING_ZEROS:
        case IRON_INTR_COUNT_ONES:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, int_t);
        case IRON_INTR_CLEAR_LOWEST_BIT:
        case IRON_INTR_LOWEST_BIT:
        case IRON_INTR_BYTE_SWAP:
        case IRON_INTR_PREFIX_XOR:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, recv_t);
        case IRON_INTR_ROTATE_LEFT:
        case IRON_INTR_ROTATE_RIGHT:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, int_t);
            return intr_finish(mc, info->id, recv_t);
        case IRON_INTR_MUL_WIDE:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, recv_t);
            return intr_finish(mc, info->id, intr_tuple2(ctx, recv_t, intr_unsigned_of(recv_t)));
        case IRON_INTR_MUL_HIGH:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, recv_t);
            return intr_finish(mc, info->id, recv_t);
        case IRON_INTR_ADD_OVERFLOW:
        case IRON_INTR_SUB_OVERFLOW:
        case IRON_INTR_MUL_OVERFLOW:
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, recv_t);
            return intr_finish(mc, info->id, intr_tuple2(ctx, recv_t, bool_t));
        case IRON_INTR_ADD_CARRY:
            if (!intr_argc(ctx, mc, 2, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, recv_t);
            intr_arg(ctx, mc, 1, bool_t);
            return intr_finish(mc, info->id, intr_tuple2(ctx, recv_t, bool_t));
        case IRON_INTR_TO_BITS:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, intr_unsigned_of(recv_t));

        /* ── views ── */
        case IRON_INTR_STRING_BYTES:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, iron_type_make_view(ctx->arena, u8_t, false));
        case IRON_INTR_LIST_VIEW:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, iron_type_make_view(ctx->arena, elem, false));
        case IRON_INTR_LIST_VIEW_MUT:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            check_array_mutable(ctx, mc->object, mc->span, "take a writable view of");
            return intr_finish(mc, info->id, iron_type_make_view(ctx->arena, elem, true));
        case IRON_INTR_LIST_SPARE:
        case IRON_INTR_LIST_COMMIT: {
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, int_t);
            if (recv_t->array.size >= 0) {
                char msg[256];
                snprintf(msg, sizeof(msg), "'%s' is only for dynamic lists, not '%s'",
                         mc->method, iron_type_to_string(recv_t, ctx->arena));
                emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                           "a fixed-size array has no spare capacity; use view_mut()");
                return intr_error(mc);
            }
            if (!intr_is_scalar(elem)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "'%s' needs a list of numbers or Bools, not '%s'",
                         mc->method, iron_type_to_string(recv_t, ctx->arena));
                emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                           "spare capacity is zeroed memory, which is a value only for "
                           "numbers and Bools; push the elements instead");
                return intr_error(mc);
            }
            check_array_mutable(ctx, mc->object, mc->span,
                                info->id == IRON_INTR_LIST_SPARE ? "reserve spare room in"
                                                                 : "commit to");
            return intr_finish(mc, info->id,
                               info->id == IRON_INTR_LIST_SPARE
                                   ? iron_type_make_view(ctx->arena, elem, true) : void_t);
        }
        case IRON_INTR_VIEW_LEN:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, int_t);
        case IRON_INTR_VIEW_SLICE:
            if (!intr_argc(ctx, mc, 2, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, int_t);
            intr_arg(ctx, mc, 1, int_t);
            return intr_finish(mc, info->id, recv_t);
        case IRON_INTR_VIEW_INDEX_OF:
        case IRON_INTR_VIEW_STARTS_WITH:
        case IRON_INTR_VIEW_ENDS_WITH:
        case IRON_INTR_VIEW_EQUALS:
        case IRON_INTR_VIEW_FILL:
        case IRON_INTR_VIEW_COPY_FROM:
        case IRON_INTR_VIEW_TO_LIST: {
            int want = info->id == IRON_INTR_VIEW_TO_LIST ? 0 : 1;
            if (!intr_argc(ctx, mc, want, info)) return intr_error(mc);
            if (!intr_is_scalar(elem)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "'%s' needs a view of numbers or Bools, not '%s'",
                         mc->method, iron_type_to_string(recv_t, ctx->arena));
                emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                           "index the view and compare or copy the elements one by one");
                for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                return intr_error(mc);
            }
            Iron_Type *res = bool_t;
            if (info->id == IRON_INTR_VIEW_INDEX_OF || info->id == IRON_INTR_VIEW_FILL) {
                intr_arg(ctx, mc, 0, elem);
                /* index_of reports an absent element as null (#1874). */
                res = info->id == IRON_INTR_VIEW_INDEX_OF
                          ? iron_type_make_nullable(ctx->arena, int_t) : void_t;
                if (!res) res = iron_type_make_primitive(IRON_TYPE_ERROR);
            } else if (info->id == IRON_INTR_VIEW_TO_LIST) {
                res = iron_type_make_array(ctx->arena, elem, -1, false);
            } else {
                intr_arg(ctx, mc, 0, iron_type_make_view(ctx->arena, elem, false));
                if (info->id == IRON_INTR_VIEW_COPY_FROM) res = void_t;
            }
            return intr_finish(mc, info->id, res);
        }
        case IRON_INTR_VIEW_TO_STRING:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, iron_type_make_primitive(IRON_TYPE_STRING));
        case IRON_INTR_VIEW_LOAD_U64_LE_OR:
            if (!intr_argc(ctx, mc, 2, info)) return intr_error(mc);
            intr_arg(ctx, mc, 0, int_t);
            intr_arg(ctx, mc, 1, u8_t);
            return intr_finish(mc, info->id, iron_type_make_primitive(IRON_TYPE_UINT64));
        case IRON_INTR_VIEW_AS_READ:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, iron_type_make_view(ctx->arena, elem, false));

        /* ── StringBuilder ── */
        case IRON_INTR_SB_PUSH_BYTE:
        case IRON_INTR_SB_PUSH_BYTES:
        case IRON_INTR_SB_PUSH_STR:
        case IRON_INTR_SB_PUSH_INT:
        case IRON_INTR_SB_PUSH_UINT:
        case IRON_INTR_SB_COMMIT:
        case IRON_INTR_SB_RESERVE:
        case IRON_INTR_SB_SPARE: {
            if (!intr_argc(ctx, mc, 1, info)) return intr_error(mc);
            Iron_Type *pt = int_t;
            if (info->id == IRON_INTR_SB_PUSH_BYTE) pt = u8_t;
            else if (info->id == IRON_INTR_SB_PUSH_BYTES)
                pt = iron_type_make_view(ctx->arena, u8_t, false);
            else if (info->id == IRON_INTR_SB_PUSH_STR)
                pt = iron_type_make_primitive(IRON_TYPE_STRING);
            else if (info->id == IRON_INTR_SB_PUSH_UINT)
                pt = iron_type_make_primitive(IRON_TYPE_UINT64);
            intr_arg(ctx, mc, 0, pt);
            check_mutating_receiver(ctx, mc, mc->object);
            return intr_finish(mc, info->id,
                               info->id == IRON_INTR_SB_SPARE
                                   ? iron_type_make_view(ctx->arena, u8_t, true) : void_t);
        }
        case IRON_INTR_SB_FINISH:
        case IRON_INTR_SB_CLEAR:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            check_mutating_receiver(ctx, mc, mc->object);
            return intr_finish(mc, info->id,
                               info->id == IRON_INTR_SB_FINISH
                                   ? iron_type_make_primitive(IRON_TYPE_STRING) : void_t);
        case IRON_INTR_SB_LEN:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, int_t);
        case IRON_INTR_SB_BYTES:
            if (!intr_argc(ctx, mc, 0, info)) return intr_error(mc);
            return intr_finish(mc, info->id, iron_type_make_view(ctx->arena, u8_t, false));
        default:
            return NULL;
    }
}

/* ── Runtime-backed container construction ──────────────────────────── */

/* The stdlib containers whose storage lives in the C runtime are
 * constructed with the ordinary object syntax (`Channel[Int](4)`,
 * `Mutex[Int](0)`, `RWLock[Int](0)`, `Box(v)`, `Arena(bytes)`). Returns
 * the internal namespace method such a construct is checked and lowered
 * as, or NULL for every other type name. */
static const char *ctor_desugar_method(const char *type_name) {
    static const char *const containers[] = {
        "Channel", "Mutex", "RWLock", "Box", "Arena",
    };
    for (size_t i = 0; i < sizeof(containers) / sizeof(containers[0]); i++)
        if (strcmp(type_name, containers[i]) == 0) return "new";
    return NULL;
}

static Iron_Node *type_ann_from_expr(TypeCtx *ctx, Iron_Node *n);

/* `Box.null()`: its element type comes only from where it is used. */
static bool is_box_null_call(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    return mc->method && strcmp(mc->method, "null") == 0 && mc->object &&
           mc->object->kind == IRON_NODE_IDENT && ((Iron_Ident *)mc->object)->name &&
           strcmp(((Iron_Ident *)mc->object)->name, "Box") == 0;
}

/* The expected type recorded for `node` by check_expr_with_expected, or
 * NULL. Read once: nested calls never see their parent's. */
static Iron_Type *take_expected(TypeCtx *ctx, Iron_Node *node) {
    if (!node || ctx->expected_node != node) return NULL;
    Iron_Type *t = ctx->expected_type;
    ctx->expected_node = NULL;
    ctx->expected_type = NULL;
    return t;
}

/* The library container `name` (Channel, Mutex, Box, Map, ...) that the
 * expected type is, through an `rc` handle too; NULL otherwise. */
static Iron_Type *expected_container(Iron_Type *expd, const char *name) {
    if (expd && expd->kind == IRON_TYPE_NULLABLE) expd = expd->nullable.inner;
    if (expd && expd->kind == IRON_TYPE_RC) expd = expd->rc.inner;
    if (!expd || expd->kind != IRON_TYPE_OBJECT || !expd->object.decl ||
        !expd->object.decl->name || !expd->object.elem || !name ||
        strcmp(expd->object.decl->name, name) != 0)
        return NULL;
    return expd;
}

/* Bind the type parameters of the generic object `tmpl` that are still open
 * from an expected instance of it (`val s: Stack[Int] = Stack()`). */
static void bind_from_expected_instance(Iron_Node *tmpl, Iron_Type *expd,
                                        Iron_Type **bind, int ngp) {
    if (expd && expd->kind == IRON_TYPE_NULLABLE) expd = expd->nullable.inner;
    if (expd && expd->kind == IRON_TYPE_RC) expd = expd->rc.inner;
    if (!expd || expd->kind != IRON_TYPE_OBJECT || !expd->object.decl ||
        !expd->object.decl->name)
        return;
    /* Instance names always contain "__"; the registry may hold names of
     * a program already freed (several programs per process in tests). */
    if (!strstr(expd->object.decl->name, "__")) return;
    Iron_Type **iargs = NULL;
    int iargc = 0;
    Iron_Node *inst_of = iron_generics_instance_of(expd->object.decl->name, &iargs, &iargc);
    if (inst_of != tmpl || !iargs) return;
    for (int i = 0; i < ngp && i < iargc; i++)
        if (!bind[i]) bind[i] = iargs[i];
}

/* `Channel[Int](4)`: build the `Channel.new(4)` call the pipeline knows,
 * type-check it, and apply the explicit type argument to the result. The
 * synthesized call is returned through *desugared for the lowering. */
/* `name` is "Simd" or "Mask" followed by `end` ('\0' for the name itself,
 * '[' for the spelling of a written-out type). Called on every identifier
 * a call, method call or index starts with, so it rejects at the first
 * byte instead of calling strcmp. */
static inline bool simd_base_name(const char *n, char end) {
    if (!n) return false;
    bool base = n[0] == 'S' ? (n[1] == 'i' && n[2] == 'm' && n[3] == 'd')
              : n[0] == 'M' && n[1] == 'a' && n[2] == 's' && n[3] == 'k';
    return base && n[4] == end;
}

/* `Simd` or `Mask` as the base of a type written in expression position:
 * the resolver left the name with no symbol because nothing declares it
 * (resolve.c, is_written_out_builtin_type). */
static bool is_simd_type_base(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    Iron_Ident *id = (Iron_Ident *)n;
    return !id->resolved_sym && simd_base_name(id->name, '\0');
}

/* The identifier simd_written_type puts in place of `Simd[UInt8, 16]`: its
 * name is the type's spelling, which no binding can have, and its symbol
 * holds the type. NULL for any other node. */
static Iron_Type *simd_written_type_ident(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return NULL;
    Iron_Ident *id = (Iron_Ident *)n;
    Iron_Symbol *s = id->resolved_sym;
    return s && s->sym_kind == IRON_SYM_TYPE && s->type && s->type->kind == IRON_TYPE_SIMD &&
           simd_base_name(id->name, '[') ? s->type : NULL;
}

/* `Simd[UInt8, 64]` or `Mask[UInt8, 16]` as a receiver or callee (#1506).
 * NULL when *slot is not that form. The error type when the type is not
 * valid, reported where it is written as in a type annotation (E0371).
 * Otherwise the vector or mask type, and *slot is replaced by an
 * identifier bound to it, so the rest of the checker and the later passes
 * see a named type, as they do for `Int64.from_bits(u)`. A later visit of
 * the same node finds that identifier. */
static Iron_Type *simd_written_type(TypeCtx *ctx, Iron_Node **slot) {
    Iron_Node *n = *slot;
    Iron_Type *done = simd_written_type_ident(n);
    if (done) return done;
    if (!n || n->kind != IRON_NODE_INDEX || !is_simd_type_base(((Iron_IndexExpr *)n)->object))
        return NULL;
    Iron_Node *ann = type_ann_from_expr(ctx, n);
    if (!ann) {
        emit_error(ctx, IRON_ERR_SIMD_SHAPE, n->span, "invalid SIMD lane type or count",
                   "use a fixed-width numeric lane and a supported power-of-two count");
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    Iron_Type *t = resolve_type_annotation(ctx, ann);
    if (!t || t->kind != IRON_TYPE_SIMD) {
        /* An error type was reported where it was made. */
        if (!t || t->kind != IRON_TYPE_ERROR)
            emit_error(ctx, IRON_ERR_SIMD_SHAPE, n->span, "invalid SIMD lane type or count",
                       "use a fixed-width numeric lane and a supported power-of-two count");
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    Iron_Ident *id = ARENA_ALLOC(ctx->arena, Iron_Ident);
    const char *name = iron_type_to_string(t, ctx->arena);
    Iron_Symbol *sym = id && name
        ? iron_symbol_create(ctx->arena, name, IRON_SYM_TYPE, NULL, n->span) : NULL;
    if (!sym) iron_oom_abort("typecheck.c:simd_written_type");
    memset(id, 0, sizeof(*id));
    sym->type = t;
    id->kind = IRON_NODE_IDENT;
    id->span = n->span;
    id->name = name;
    id->resolved_sym = sym;
    id->resolved_type = t;
    *slot = (Iron_Node *)id;
    return t;
}

/* Inline first-byte test before the helpers below: they run on the
 * receiver or callee of every call, and the build the check budgets
 * measure does not inline. */
#define SIMD_NAME_START(n) ((n) && ((n)[0] == 'S' || (n)[0] == 'M'))

/* The receiver or callee `n` may be a written-out vector type: an index,
 * or an identifier starting like one. simd_written_type decides. */
#define SIMD_WRITTEN_TYPE_CANDIDATE(n) \
    ((n) && ((n)->kind == IRON_NODE_INDEX || \
             ((n)->kind == IRON_NODE_IDENT && SIMD_NAME_START(((Iron_Ident *)(n))->name))))

/* `type_sym`: the symbol of a vector type written out (simd_written_type);
 * NULL for a name, which is looked up. */
static Iron_Type *check_container_construct(TypeCtx *ctx, const char *type_name,
                                            Iron_Node **generic_args, int generic_arg_count,
                                            Iron_Node **args, int arg_count,
                                            Iron_Span span, Iron_Node **desugared,
                                            Iron_Type *expd, Iron_Symbol *type_sym) {
    Iron_Ident *ns = (Iron_Ident *)iron_arena_alloc(ctx->arena, sizeof(Iron_Ident),
                                                    _Alignof(Iron_Ident));
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)iron_arena_alloc(
        ctx->arena, sizeof(Iron_MethodCallExpr), _Alignof(Iron_MethodCallExpr));
    if (!ns || !mc) iron_oom_abort("typecheck.c:check_container_construct");
    memset(ns, 0, sizeof *ns);
    memset(mc, 0, sizeof *mc);
    ns->kind = IRON_NODE_IDENT;
    ns->span = span;
    ns->name = type_name;
    ns->resolved_sym = type_sym ? type_sym : iron_scope_lookup(ctx->global_scope, type_name);
    mc->kind = IRON_NODE_METHOD_CALL;
    mc->span = span;
    mc->object = (Iron_Node *)ns;
    mc->method = ctor_desugar_method(type_name);
    mc->args = args;
    mc->arg_count = arg_count;
    mc->is_ctor_desugar = true;
    *desugared = (Iron_Node *)mc;
    if (simd_written_type_ident((Iron_Node *)ns)) {
        mc->method = "from_lanes";
        return check_intrinsic_static(ctx, mc, type_name);
    }

    /* Channel[T](capacity), Mutex[T](value), RWLock[T](value): one
     * argument, and a channel's capacity is an integer. The C called the
     * runtime constructor with whatever was written. */
    bool one_arg_ctor = strcmp(type_name, "Channel") == 0 || strcmp(type_name, "Mutex") == 0 ||
                        strcmp(type_name, "RWLock") == 0;
    if (one_arg_ctor && arg_count != 1) {
        char msg[128];
        snprintf(msg, sizeof(msg), "'%s' is constructed with 1 argument, got %d",
                 type_name, arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, span, msg,
                   strcmp(type_name, "Channel") == 0 ? "Channel[T](capacity)"
                                                     : "the value it guards");
        for (int i = 0; i < arg_count; i++) check_expr(ctx, args[i]);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    Iron_Type *explicit_elem = NULL;
    if (generic_arg_count == 1) {
        Iron_Node *ga = type_ann_from_expr(ctx, generic_args[0]);
        explicit_elem = ga ? resolve_type_annotation(ctx, ga) : NULL;
    }
    /* Mutex(v), RWLock(v) and Box(v) take their element type from the
     * value. A type argument or an expected type that names the element
     * is the type the value is checked against, and the element type when
     * the value is assignable to it: `Mutex[Int?](null)` and
     * `val m: Mutex[Int?] = Mutex(5)` hold an Int?, not a Null or an Int. */
    Iron_Type *want_elem = NULL;
    if (arg_count == 1 && (strcmp(type_name, "Mutex") == 0 ||
                           strcmp(type_name, "RWLock") == 0 || strcmp(type_name, "Box") == 0)) {
        Iron_Type *container = expected_container(expd, type_name);
        want_elem = explicit_elem ? explicit_elem : container ? container->object.elem : NULL;
        if (want_elem) check_expected(ctx, &args[0], want_elem, "the element", false);
    }
    Iron_Type *t = check_expr(ctx, (Iron_Node *)mc);
    if (!t || t->kind == IRON_TYPE_ERROR) return iron_type_make_primitive(IRON_TYPE_ERROR);
    if (want_elem && want_elem->kind != IRON_TYPE_ERROR && t->kind == IRON_TYPE_OBJECT &&
        t->object.elem && t->object.elem->kind != IRON_TYPE_ERROR &&
        !iron_type_equals(t->object.elem, want_elem)) {
        if (is_int_literal_narrowing(want_elem, t->object.elem, args[0])) {
            /* `Mutex[Int32](3)`: the literal is an Int32. */
            ((Iron_ExprNode *)args[0])->resolved_type = want_elem;
            t->object.elem = want_elem;
        } else if (types_assignable(want_elem, t->object.elem)) {
            t->object.elem = want_elem;
        }
    }
    if (strcmp(type_name, "Channel") == 0 && arg_count == 1 && args[0]) {
        Iron_Type *ct = ((Iron_ExprNode *)args[0])->resolved_type;
        if (ct && ct->kind != IRON_TYPE_ERROR && !iron_type_is_integer(ct)) {
            char msg[256];
            snprintf(msg, sizeof(msg), "the capacity of a Channel is an Int, got '%s'",
                     iron_type_to_string(ct, ctx->arena));
            emit_error(ctx, IRON_ERR_ARG_TYPE, args[0]->span, msg, NULL);
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
    }

    bool generic = strcmp(type_name, "Arena") != 0;
    if (generic_arg_count > 0 && !generic) {
        char msg[128];
        snprintf(msg, sizeof(msg), "'%s' takes no type arguments", type_name);
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg, NULL);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    if (generic_arg_count > 1) {
        char msg[128];
        snprintf(msg, sizeof(msg), "'%s' takes one type argument, got %d",
                 type_name, generic_arg_count);
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg, NULL);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    if (generic_arg_count == 1 && t->kind == IRON_TYPE_OBJECT) {
        Iron_Type *elem = explicit_elem;
        if (!elem || elem->kind == IRON_TYPE_ERROR)
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        if (t->object.elem && !iron_type_equals(t->object.elem, elem)) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "'%s[%s]' constructed from a value of type '%s'",
                     type_name, iron_type_to_string(elem, ctx->arena),
                     iron_type_to_string(t->object.elem, ctx->arena));
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg, NULL);
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        t->object.elem = elem;
    }
    if (generic && generic_arg_count == 0 && t->kind == IRON_TYPE_OBJECT && !t->object.elem) {
        /* `val ch: Channel[Int] = Channel(4)`: the expected type carries
         * the element type no argument does (#626). */
        Iron_Type *ec = expected_container(expd, type_name);
        if (ec) t->object.elem = ec->object.elem;
    }
    if (generic && t->kind == IRON_TYPE_OBJECT && !t->object.elem) {
        /* A channel's element type is not among its arguments. */
        char msg[128], hint[128];
        snprintf(msg, sizeof(msg), "cannot infer the element type of '%s'", type_name);
        snprintf(hint, sizeof(hint), "write it explicitly, e.g. %s[Int](%s), or give the "
                 "binding a type", type_name, strcmp(type_name, "Channel") == 0 ? "4" : "0");
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg, hint);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    return t;
}

/* ── Hash containers: Map[K, V] and Set[T] ──────────────────────────── */

/* 'M' for a Map object type, 'S' for a Set, 0 otherwise. */
static char hash_container_kind(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return 0;
    if (strcmp(t->object.decl->name, "Map") == 0) return 'M';
    if (strcmp(t->object.decl->name, "Set") == 0) return 'S';
    return 0;
}

/* `Map[String, Int]()` / `Set[Int]()`: the type arguments are required
 * (nothing else carries them) and the key must satisfy Hashable, which the
 * stdlib declaration states as the generic bound. The construct lowers as
 * the namespace call `Map.new()` (hir_to_lir.c maps it to the per-type
 * `_create`), carried through *desugared like the other containers. */
static Iron_Type *check_hash_construct(TypeCtx *ctx, const char *type_name,
                                       Iron_Node **generic_args, int generic_arg_count,
                                       Iron_Node **args, int arg_count,
                                       Iron_Span span, Iron_Node **desugared,
                                       Iron_Type *expd) {
    bool is_map = strcmp(type_name, "Map") == 0;
    int want = is_map ? 2 : 1;
    for (int i = 0; i < arg_count; i++) check_expr(ctx, args[i]);
    /* `var m: Map[String, Int] = Map()`: the omitted type arguments come
     * from the expected type (#626). */
    Iron_Type *ec = generic_arg_count == 0 ? expected_container(expd, type_name) : NULL;
    if (ec && is_map && !ec->object.elem2) ec = NULL;
    if (!ec && generic_arg_count != want) {
        char msg[256], hint[128];
        snprintf(msg, sizeof(msg), "'%s' takes %d type argument(s), got %d",
                 type_name, want, generic_arg_count);
        snprintf(hint, sizeof(hint), "write them explicitly, e.g. %s, or give the binding a type",
                 is_map ? "Map[String, Int]()" : "Set[Int]()");
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, msg, hint);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    if (arg_count != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "'%s' is constructed empty: it takes no arguments", type_name);
        emit_error(ctx, IRON_ERR_ARG_COUNT, span, msg, NULL);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    Iron_Type *targs[2] = { NULL, NULL };
    if (ec) {
        targs[0] = ec->object.elem;
        targs[1] = is_map ? ec->object.elem2 : NULL;
    }
    for (int i = 0; !ec && i < want; i++) {
        Iron_Node *ann = type_ann_from_expr(ctx, generic_args[i]);
        if (!ann) {
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, generic_args[i]->span,
                       "expected a type here", NULL);
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        targs[i] = resolve_type_annotation(ctx, ann);
        if (!targs[i] || targs[i]->kind == IRON_TYPE_ERROR)
            return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, type_name);
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_OBJECT_DECL) {
        emit_error(ctx, IRON_ERR_NOT_CALLABLE, span, "the standard library declaration of this type is missing", NULL);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    Iron_ObjectDecl *od = (Iron_ObjectDecl *)sym->decl_node;
    int errs_before = ctx->diags->error_count;
    check_generic_constraints(ctx, od->generic_params, od->generic_param_count, targs, want, span);
    if (ctx->diags->error_count != errs_before) return iron_type_make_primitive(IRON_TYPE_ERROR);

    Iron_Type *t = iron_type_make_object(ctx->arena, od);
    if (!t) return iron_type_make_primitive(IRON_TYPE_ERROR);
    t->object.elem = targs[0];
    t->object.elem2 = is_map ? targs[1] : NULL;

    Iron_Ident *ns = (Iron_Ident *)iron_arena_alloc(ctx->arena, sizeof(Iron_Ident), _Alignof(Iron_Ident));
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)iron_arena_alloc(
        ctx->arena, sizeof(Iron_MethodCallExpr), _Alignof(Iron_MethodCallExpr));
    if (!ns || !mc) iron_oom_abort("typecheck.c:check_hash_construct");
    memset(ns, 0, sizeof *ns);
    memset(mc, 0, sizeof *mc);
    ns->kind = IRON_NODE_IDENT;
    ns->span = span;
    ns->name = type_name;
    ns->resolved_sym = sym;
    ns->resolved_type = t;
    mc->kind = IRON_NODE_METHOD_CALL;
    mc->span = span;
    mc->object = (Iron_Node *)ns;
    mc->method = "new";
    mc->is_ctor_desugar = true;
    mc->resolved_type = t;
    *desugared = (Iron_Node *)mc;
    return t;
}

/* The method surface of Map[K, V] and Set[T]. Returns NULL when `m` is
 * not one of their methods (the caller reports it). Mutators need a
 * mutable receiver like list mutators do. */
static Iron_Type *check_hash_method(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                    Iron_Type *recv, char kind) {
    const char *m = mc->method;
    mc->is_builtin_len = strcmp(m, "len") == 0;
    Iron_Type *K = recv->object.elem;
    Iron_Type *V = recv->object.elem2;
    Iron_Type *want[2] = { NULL, NULL };
    int nwant = 0;
    Iron_Type *result = NULL;
    bool mutator = false;
    Iron_Type *bool_t = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *void_t = iron_type_make_primitive(IRON_TYPE_VOID);
    if (kind == 'M') {
        if (strcmp(m, "put") == 0)         { want[0] = K; want[1] = V; nwant = 2; result = void_t; mutator = true; }
        else if (strcmp(m, "get") == 0)    { want[0] = K; nwant = 1; result = V; }
        else if (strcmp(m, "get_or") == 0) { want[0] = K; want[1] = V; nwant = 2; result = V; }
        else if (strcmp(m, "has") == 0)    { want[0] = K; nwant = 1; result = bool_t; }
        else if (strcmp(m, "remove") == 0) { want[0] = K; nwant = 1; result = bool_t; mutator = true; }
        else if (strcmp(m, "len") == 0)    { result = int_t; }
        else if (strcmp(m, "clear") == 0)  { result = void_t; mutator = true; }
        else if (strcmp(m, "keys") == 0)   { result = iron_type_make_array(ctx->arena, K, -1, false); }
        else if (strcmp(m, "values") == 0) { result = iron_type_make_array(ctx->arena, V, -1, false); }
        else if (strcmp(m, "copy") == 0)   { result = recv; }
        else if (strcmp(m, "take") == 0)   { result = recv; mutator = true; }
        else return NULL;
    } else {
        if (strcmp(m, "add") == 0)         { want[0] = K; nwant = 1; result = bool_t; mutator = true; }
        else if (strcmp(m, "has") == 0)    { want[0] = K; nwant = 1; result = bool_t; }
        else if (strcmp(m, "remove") == 0) { want[0] = K; nwant = 1; result = bool_t; mutator = true; }
        else if (strcmp(m, "len") == 0)    { result = int_t; }
        else if (strcmp(m, "clear") == 0)  { result = void_t; mutator = true; }
        else if (strcmp(m, "values") == 0) { result = iron_type_make_array(ctx->arena, K, -1, false); }
        else if (strcmp(m, "copy") == 0)   { result = recv; }
        else if (strcmp(m, "take") == 0)   { result = recv; mutator = true; }
        else return NULL;
    }
    if (mc->arg_count != nwant) {
        char msg[256];
        snprintf(msg, sizeof(msg), "'%s' expects %d argument(s), got %d", m, nwant, mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    for (int i = 0; i < nwant; i++) {
        Iron_Type *at = check_expected(ctx, &mc->args[i], want[i], "the element", false);
        if (at && at->kind != IRON_TYPE_ERROR && want[i] && !types_assignable(want[i], at) &&
            !is_int_literal_narrowing(want[i], at, mc->args[i])) {
            char msg[320];
            snprintf(msg, sizeof(msg), "'%s' argument %d expects '%s', got '%s'", m, i + 1,
                     iron_type_to_string(want[i], ctx->arena), iron_type_to_string(at, ctx->arena));
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->args[i]->span, msg, NULL);
            return iron_type_make_primitive(IRON_TYPE_ERROR);
        }
    }
    if (mutator) {
        (void)iterated_collection_changed(ctx, mc->object, mc->span, "modify");
        Iron_Type *rt = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
        if (!(rt && rt->kind == IRON_TYPE_RC))
            check_array_mutable(ctx, mc->object, mc->span, "modify");
    }
    /* keys() / values() build a list of the keys or values: of a tuple
     * value it is a list of tuples, which no list type names (#1312). */
    if (result && result->kind == IRON_TYPE_ARRAY && result->array.elem &&
        type_is_tuple_elem(result->array.elem)) {
        report_tuple_list(ctx, mc->span);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    /* A table owns its nocopy keys and values exactly as a list owns its
     * elements (#1313): `get` lends the value (list_ownership.c), and
     * anything that hands out a second owner of one is E0286: copy(),
     * keys() / values() (fresh lists of copies) and get_or (a copy, or
     * the default, whichever the key decides). */
    {
        const Iron_Type *knc = iron_type_held_nocopy_part(K);
        const Iron_Type *vnc = V ? iron_type_held_nocopy_part(V) : NULL;
        const Iron_Type *nc = NULL;
        const char *help = NULL;
        if (strcmp(m, "copy") == 0) {
            nc = knc ? knc : vnc;
            help = "use take() on a mutable table to transfer its entries, or store shared references to share them";
        } else if (kind == 'M' && strcmp(m, "get_or") == 0) {
            nc = vnc;
            help = "test has(k) and read the value in place with get(k), which lends it";
        } else if (kind == 'M' && strcmp(m, "values") == 0) {
            nc = vnc;
            help = "iterate the table with `for (k, v) in m`, which lends each value";
        } else if (strcmp(m, "keys") == 0 || (kind == 'S' && strcmp(m, "values") == 0)) {
            nc = knc;
            help = "store shared references as keys to read them out of the table";
        }
        if (nc && mc->object) {
            char op[32];
            snprintf(op, sizeof(op), "%s()", m);
            iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, false, nc,
                               iron_arena_strdup(ctx->arena, op, strlen(op)), help);
        }
    }
    return result ? result : iron_type_make_primitive(IRON_TYPE_ERROR);
}

/* The value argument of ch.send(v), guard.set(v) and write_guard.set(v):
 * one argument of the element type (it was not checked, so a value of
 * another type reached the C compiler). */
static void check_resource_value_arg(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                     const char *type_name, Iron_Type *elem) {
    if (mc->arg_count != 1) {
        char msg[256];
        snprintf(msg, sizeof(msg), "'%s.%s' expects 1 argument(s), got %d",
                 type_name, mc->method, mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
        return;
    }
    Iron_Type *at = check_expected(ctx, &mc->args[0], elem, "the element", false);
    if (elem && at && at->kind != IRON_TYPE_ERROR && elem->kind != IRON_TYPE_ERROR &&
        !types_assignable(elem, at) && !is_int_literal_narrowing(elem, at, mc->args[0])) {
        char msg[320];
        snprintf(msg, sizeof(msg), "argument 1 of '%s.%s' type mismatch: expected '%s', got '%s'",
                 type_name, mc->method, iron_type_to_string(elem, ctx->arena),
                 iron_type_to_string(at, ctx->arena));
        emit_error(ctx, IRON_ERR_ARG_TYPE, mc->args[0]->span, msg, NULL);
    }
}

/* ── User generics: instantiation at call sites (see generics.h) ──────── */

/* A type written in expression position (`f[Int]`, `C[Int]`) as an
 * annotation: an identifier, or `X[Y]` for a generic type argument. */
static Iron_Node *type_ann_from_expr(TypeCtx *ctx, Iron_Node *n) {
    if (!n) return NULL;
    if (n->kind == IRON_NODE_TYPE_ANNOTATION) return n;
    if (n->kind == IRON_NODE_IDENT) {
        Iron_TypeAnnotation *ta = ARENA_ALLOC(ctx->arena, Iron_TypeAnnotation);
        if (!ta) return NULL;
        memset(ta, 0, sizeof(*ta));
        ta->kind = IRON_NODE_TYPE_ANNOTATION;
        ta->span = n->span;
        ta->name = ((Iron_Ident *)n)->name;
        return (Iron_Node *)ta;
    }
    if (n->kind == IRON_NODE_INDEX) {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
        Iron_TypeAnnotation *base = (Iron_TypeAnnotation *)type_ann_from_expr(ctx, ix->object);
        if (!base) return NULL;
        if (ix->type_args) {
            /* `Map[String, Int]` written as a type argument. */
            for (int i = 0; i < ix->type_arg_count; i++) {
                Iron_Node *arg;
                if (i == 1 && ix->type_args[i] && ix->type_args[i]->kind == IRON_NODE_INT_LIT &&
                    simd_base_name(base->name, '\0')) {
                    /* The lane count of `Simd[UInt8, 16]`, as the type
                     * parser reads it (a width named by its digits). */
                    Iron_TypeAnnotation *w = ARENA_ALLOC(ctx->arena, Iron_TypeAnnotation);
                    if (!w) return NULL;
                    memset(w, 0, sizeof(*w));
                    w->kind = IRON_NODE_TYPE_ANNOTATION;
                    w->span = ix->type_args[i]->span;
                    w->name = ((Iron_IntLit *)ix->type_args[i])->value;
                    arg = (Iron_Node *)w;
                } else {
                    arg = type_ann_from_expr(ctx, ix->type_args[i]);
                }
                if (!arg) return NULL;
                IRON_ARENA_ARR_PUSH(ctx->arena, base->generic_args,
                                    base->generic_arg_count, arg);
                base->generic_arg_count++;
            }
            return (Iron_Node *)base;
        }
        Iron_Node *arg = type_ann_from_expr(ctx, ix->index);
        if (!arg) return NULL;
        IRON_ARENA_ARR_PUSH(ctx->arena, base->generic_args,
                            base->generic_arg_count, arg);
        base->generic_arg_count++;
        return (Iron_Node *)base;
    }
    if (n->kind == IRON_NODE_RC) {
        /* `rc T` written as a type argument. */
        Iron_Node *inner = type_ann_from_expr(ctx, ((Iron_RcExpr *)n)->inner);
        if (!inner) return NULL;
        Iron_TypeAnnotation *ta = ARENA_ALLOC(ctx->arena, Iron_TypeAnnotation);
        if (!ta) return NULL;
        memset(ta, 0, sizeof(*ta));
        ta->kind = IRON_NODE_TYPE_ANNOTATION;
        ta->span = n->span;
        ta->is_rc = true;
        ta->rc_inner = inner;
        return (Iron_Node *)ta;
    }
    if (n->kind == IRON_NODE_WEAK_RC_NULL && ((Iron_WeakRcNullExpr *)n)->is_alloc_form) {
        /* `weak rc T` in a list literal written as a type argument
         * (`Map[String, [weak rc T]]()`). */
        Iron_Node *inner = type_ann_from_expr(ctx, ((Iron_WeakRcNullExpr *)n)->alloc_inner);
        if (!inner) return NULL;
        Iron_TypeAnnotation *ta = ARENA_ALLOC(ctx->arena, Iron_TypeAnnotation);
        if (!ta) return NULL;
        memset(ta, 0, sizeof(*ta));
        ta->kind = IRON_NODE_TYPE_ANNOTATION;
        ta->span = n->span;
        ta->is_weak_rc = true;
        ta->weak_rc_inner = inner;
        return (Iron_Node *)ta;
    }
    if (n->kind == IRON_NODE_ARRAY_LIT && ((Iron_ArrayLit *)n)->type_ann &&
        ((Iron_ArrayLit *)n)->type_ann->kind == IRON_NODE_TYPE_ANNOTATION &&
        ((Iron_TypeAnnotation *)((Iron_ArrayLit *)n)->type_ann)->is_tuple) {
        /* `(Int, String)` written as a type argument: a tuple type
         * (`ident[(Int, [String])](t)`). */
        Iron_ArrayLit *al = (Iron_ArrayLit *)n;
        Iron_TypeAnnotation *ta = ARENA_ALLOC(ctx->arena, Iron_TypeAnnotation);
        if (!ta) return NULL;
        memset(ta, 0, sizeof(*ta));
        ta->kind = IRON_NODE_TYPE_ANNOTATION;
        ta->span = n->span;
        ta->is_tuple = true;
        for (int i = 0; i < al->element_count; i++) {
            Iron_Node *e = type_ann_from_expr(ctx, al->elements[i]);
            if (!e) return NULL;
            IRON_ARENA_ARR_PUSH(ctx->arena, ta->tuple_elems, ta->tuple_elem_count, e);
            ta->tuple_elem_count++;
        }
        return (Iron_Node *)ta;
    }
    if (n->kind == IRON_NODE_ARRAY_LIT) {
        /* `[Int]` written as a type argument: a list of the element type;
         * `[Int; 2]` a fixed-size array of it. */
        Iron_ArrayLit *al = (Iron_ArrayLit *)n;
        Iron_Node *elem = NULL;
        if (al->type_ann && al->size && al->element_count == 0) {
            /* The parser reads `[Int; 2]` as the sized form. */
            if (al->size->kind != IRON_NODE_INT_LIT) return NULL;
            elem = al->type_ann;
        } else {
            if (al->element_count != 1 || al->size) return NULL;
            elem = type_ann_from_expr(ctx, al->elements[0]);
        }
        if (!elem) return NULL;
        Iron_TypeAnnotation *ta = ARENA_ALLOC(ctx->arena, Iron_TypeAnnotation);
        if (!ta) return NULL;
        memset(ta, 0, sizeof(*ta));
        ta->kind = IRON_NODE_TYPE_ANNOTATION;
        ta->span = n->span;
        ta->is_array = true;
        ta->array_elem_ann = elem;
        ta->array_size = al->size;
        return (Iron_Node *)ta;
    }
    return NULL;
}

/* Bind the template's type parameters by matching a parameter annotation
 * against the argument's type: `T`, `T?`, `[T]`, `func(T) -> U`. */
static void unify_generic(Iron_Node *ann_node, Iron_Type *actual,
                          Iron_Node **gps, int ngp, Iron_Type **bind) {
    if (!ann_node || ann_node->kind != IRON_NODE_TYPE_ANNOTATION || !actual) return;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann_node;
    if (actual->kind == IRON_TYPE_ERROR) return;
    if (ta->is_func) {
        if (actual->kind != IRON_TYPE_FUNC) return;
        for (int i = 0; i < ta->func_param_count && i < actual->func.param_count; i++)
            unify_generic(ta->func_params[i], actual->func.param_types[i], gps, ngp, bind);
        if (ta->func_return && actual->func.return_type)
            unify_generic(ta->func_return, actual->func.return_type, gps, ngp, bind);
        return;
    }
    Iron_Type *t = actual;
    if (ta->is_pointer) {
        /* `*T`, `*Cell[T]`, `?*T` against a pointer argument (an
         * auto-addressed binding has its own type): the pointee carries T. */
        if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner) t = t->nullable.inner;
        if (t->kind == IRON_TYPE_PTR && t->ptr.pointee) t = t->ptr.pointee;
        if (ta->pointer_pointee) unify_generic(ta->pointer_pointee, t, gps, ngp, bind);
        return;
    }
    if (ta->is_nullable && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (ta->is_array) {
        if (t->kind != IRON_TYPE_ARRAY) return;
        t = t->array.elem;
        if (ta->array_elem_ann) {
            /* [Pair[T]], [[T]], [rc T]: the element annotation carries T. */
            unify_generic(ta->array_elem_ann, t, gps, ngp, bind);
            return;
        }
    }
    if (ta->is_rc && ta->rc_inner) {
        /* `rc Cell[T]` against an rc handle. */
        if (t->kind == IRON_TYPE_RC && t->rc.inner)
            unify_generic(ta->rc_inner, t->rc.inner, gps, ngp, bind);
        return;
    }
    if (!ta->name) return;
    if (ta->generic_arg_count > 0 && t->kind == IRON_TYPE_ENUM) {
        /* `Res[T, E]` against a generic enum value: an enum instance keeps
         * its template declaration and carries the arguments (`r_ok(r)`
         * with r: Res[Int, String] could not infer T). */
        if (!t->enu.decl || !t->enu.decl->name || strcmp(t->enu.decl->name, ta->name) != 0 ||
            !t->enu.type_args)
            return;
        for (int i = 0; i < ta->generic_arg_count && i < t->enu.type_arg_count; i++)
            unify_generic(ta->generic_args[i], t->enu.type_args[i], gps, ngp, bind);
        return;
    }
    if (ta->generic_arg_count > 0 && t->kind == IRON_TYPE_OBJECT && t->object.decl &&
        t->object.decl->name && t->object.elem && strcmp(t->object.decl->name, ta->name) == 0) {
        /* A library generic (`Map[K, V]`, `Set[T]`, `Box[T]`) carries its
         * arguments in elem / elem2, not as a template instance: a
         * parameter `m: Map[K, V]` could not infer K and V. */
        unify_generic(ta->generic_args[0], t->object.elem, gps, ngp, bind);
        if (ta->generic_arg_count > 1 && t->object.elem2)
            unify_generic(ta->generic_args[1], t->object.elem2, gps, ngp, bind);
        return;
    }
    if (ta->generic_arg_count > 0) {
        /* `Pair[T]` against an instance of Pair: unify each written type
         * argument with the instance's. */
        if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return;
        Iron_Type **iargs = NULL;
        int iargc = 0;
        Iron_Node *tmpl = iron_generics_instance_of(t->object.decl->name, &iargs, &iargc);
        if (!tmpl || tmpl->kind != IRON_NODE_OBJECT_DECL || !iargs) return;
        const char *tname = ((Iron_ObjectDecl *)tmpl)->name;
        if (!tname || strcmp(tname, ta->name) != 0) return;
        for (int i = 0; i < ta->generic_arg_count && i < iargc; i++)
            unify_generic(ta->generic_args[i], iargs[i], gps, ngp, bind);
        return;
    }
    for (int i = 0; i < ngp; i++) {
        Iron_Ident *gp = (Iron_Ident *)gps[i];
        if (gp && gp->name && strcmp(gp->name, ta->name) == 0) {
            /* `null`, `Mb.No` or `weak null` decides nothing (#1208): the
             * parameter comes from another argument or the expected type. */
            bool err = false;
            if (!bind[i] && !type_hole_scan(t, 0, &err)) bind[i] = t;
            return;
        }
    }
}

/* Infer a generic object's type arguments from constructor arguments:
 * against the anonymous init's parameters when it has one, otherwise
 * against the fields in declaration order (the field-wise constructor). */
static bool arg_waits_for_param(TypeCtx *ctx, Iron_Node *n);
static void unify_lambda_written_types(TypeCtx *ctx, Iron_Node *ann, Iron_Node *arg,
                                       Iron_Node **gps, int ngp, Iron_Type **bind);

static void infer_object_generic_args(TypeCtx *ctx, Iron_ObjectDecl *od,
                                      Iron_Node **args, int argc,
                                      Iron_Type **bind) {
    Iron_MethodDecl *init = iron_find_init_by_name(ctx, od->name, NULL);
    for (int i = 0; i < argc; i++) {
        Iron_Node *ann = NULL;
        if (init) {
            if (i + 1 < init->param_count && init->params[i + 1])
                ann = ((Iron_Param *)init->params[i + 1])->type_ann;
        } else if (i < od->field_count && od->fields[i]) {
            ann = ((Iron_Field *)od->fields[i])->type_ann;
        }
        /* An argument that cannot type itself (`Pair(Map(), 1)`) fixes
         * nothing here; it is typed against its parameter once the
         * expected type has given the instance. */
        if (arg_waits_for_param(ctx, args[i])) {
            unify_lambda_written_types(ctx, ann, args[i], od->generic_params,
                                       od->generic_param_count, bind);
            continue;
        }
        Iron_Type *at = check_expr(ctx, args[i]);
        unify_generic(ann, at, od->generic_params, od->generic_param_count, bind);
    }
}

/* The instance of the generic object `tmpl` that the expected type `expd`
 * is (through `T?` and `shared`), with its type arguments; NULL otherwise. */
static Iron_ObjectDecl *expected_instance_of(Iron_Node *tmpl, Iron_Type *expd,
                                             Iron_Type ***iargs, int *iargc) {
    if (expd && expd->kind == IRON_TYPE_NULLABLE) expd = expd->nullable.inner;
    if (expd && expd->kind == IRON_TYPE_RC) expd = expd->rc.inner;
    if (!tmpl || !expd || expd->kind != IRON_TYPE_OBJECT || !expd->object.decl ||
        !expd->object.decl->name || !strstr(expd->object.decl->name, "__"))
        return NULL;
    *iargs = NULL;
    *iargc = 0;
    if (iron_generics_instance_of(expd->object.decl->name, iargs, iargc) != tmpl || !*iargs)
        return NULL;
    return expd->object.decl;
}

/* A construction of a generic object without written type arguments whose
 * arguments fit the expected instance is that instance: `Gb(A(1))` where a
 * `Gb[I1]` is expected, `Gb(1)` where a `Gb[Int?]` is, as a generic enum
 * construct is (#1279). `bind` holds what the arguments inferred; it is
 * replaced by the expected instance's arguments when every argument is
 * assignable to its parameter or field there. Otherwise it stays, and the
 * mismatch is reported against the inferred instance. An argument that
 * takes its type from its parameter (a lambda leaving out its types, an
 * open generic construction) is checked against the instance later. */
static void prefer_expected_instance(TypeCtx *ctx, Iron_Node *tmpl, Iron_Type *expd,
                                     Iron_Node **args, int argc,
                                     Iron_Type **bind, int ngp) {
    Iron_Type **iargs = NULL;
    int iargc = 0;
    Iron_ObjectDecl *inst = expected_instance_of(tmpl, expd, &iargs, &iargc);
    if (!inst || iargc != ngp) return;
    bool differs = false;
    for (int i = 0; i < ngp; i++)
        if (!bind[i] || !iargs[i] || !iron_type_equals(bind[i], iargs[i])) differs = true;
    if (!differs) return;
    Iron_MethodDecl *init = iron_find_init_by_name(ctx, inst->name, NULL);
    if (init ? init->param_count - 1 != argc : inst->field_count != argc) return;
    for (int i = 0; i < argc; i++) {
        Iron_Node *ann = init
            ? (init->params[i + 1] ? ((Iron_Param *)init->params[i + 1])->type_ann : NULL)
            : (inst->fields[i] ? ((Iron_Field *)inst->fields[i])->type_ann : NULL);
        Iron_Type *pt = ann ? resolve_type_annotation(ctx, ann) : NULL;
        if (!pt || pt->kind == IRON_TYPE_ERROR) return;
        if (arg_waits_for_param(ctx, args[i])) continue;
        Iron_Type *at = check_expected_value(ctx, args[i], pt);
        if (!at || at->kind == IRON_TYPE_ERROR ||
            (!types_assignable(pt, at) && !is_int_literal_narrowing(pt, at, args[i])))
            return;
    }
    for (int i = 0; i < ngp; i++) bind[i] = iargs[i];
}

/* `Result.is_ok()`: the receiver is the type's name, not a value. */
static bool receiver_names_type(const Iron_Node *recv) {
    if (!recv || recv->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)recv;
    return id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_TYPE;
}

static bool object_declares_method(TypeCtx *ctx, const char *type_name, const char *method);
static char hash_container_kind(const Iron_Type *t);

/* The types whose `copy()` is the builtin of #1846: every type that has no
 * `copy` of its own. Objects, interface values, tuples and optionals of
 * those are typed before this is asked. */
static bool copy_gives_the_value(TypeCtx *ctx, const Iron_Type *t) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_VOID:
        case IRON_TYPE_ERROR:
        case IRON_TYPE_NULL:
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_TUPLE:
        case IRON_TYPE_VIEW:
            return false;
        case IRON_TYPE_ARRAY:
            /* A dynamic list has its own copy(). */
            return t->array.size >= 0 || t->array.is_bounded;
        case IRON_TYPE_OBJECT:
            return false;
        case IRON_TYPE_RC: {
            /* `h.copy()` on a handle to an object that declares `copy`
             * calls that method; on a shared list it copies the list. */
            const Iron_Type *in = t->rc.inner;
            if (!in) return false;
            if (in->kind == IRON_TYPE_ARRAY || hash_container_kind(in)) return false;
            if (in->kind == IRON_TYPE_OBJECT && in->object.decl &&
                object_declares_method(ctx, in->object.decl->name, "copy"))
                return false;
            return true;
        }
        case IRON_TYPE_NULLABLE: {
            const Iron_Type *in = t->nullable.inner;
            if (!in) return false;
            if (in->kind == IRON_TYPE_OBJECT || in->kind == IRON_TYPE_INTERFACE ||
                in->kind == IRON_TYPE_TUPLE)
                return false;
            if (in->kind == IRON_TYPE_ARRAY && in->array.size < 0 && !in->array.is_bounded)
                return true;
            return copy_gives_the_value(ctx, in);
        }
        default:
            return true;
    }
}

static bool reject_narrowed_view_write(TypeCtx *ctx, Iron_Node *root, Iron_Span span);
static Iron_Type *narrowing_get(TypeCtx *ctx, const char *name);
static void narrowing_kill(TypeCtx *ctx, const char *name);
static bool arg_source_is_mutable(TypeCtx *ctx, Iron_Node *arg);
static bool is_task_handle(const Iron_Type *type);

/* A value that is never copied implicitly (manual 6.8): one that owns a
 * list, is or holds an interface value, or is or holds a nocopy part. */
static bool never_copied_implicitly(const Iron_Type *t) {
    return t && (iron_type_owns_list(t) || iron_type_holds_interface(t) ||
                 iron_type_nocopy_part(t) != NULL);
}

/* The runtime's own resources: reference counted behind their value, with
 * destroy helpers of their own. Their bindings are not moved by take(). */
static bool runtime_resource_object(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    static const char *const names[] = {
        "Box", "Mutex", "MutexGuard", "RWLock", "RWReadGuard", "RWWriteGuard",
        "Channel", "FileHandle", "Arena", "StringBuilder",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(t->object.decl->name, names[i]) == 0) return true;
    return false;
}

static void take_source_error(TypeCtx *ctx, Iron_MethodCallExpr *mc, const char *why,
                              const char *help) {
    mc->take_rejected = true;
    char msg[384];
    snprintf(msg, sizeof(msg), "cannot take() '%s': %s",
             iron_ownership_expr(mc->object, ctx->arena), why);
    emit_error(ctx, IRON_ERR_TAKE_SOURCE, mc->span, msg, help);
}

/* `x.take()` on a value that is never copied implicitly (#1473): the
 * value moves out of its place to whatever receives the call's result.
 *
 *   - `T?`: the place keeps null and stays usable; it must be mutable.
 *   - any other such type has no empty state: only a local binding of
 *     this function can be moved, and it is consumed (the flow check in
 *     take_check.c reports a later use, in every build).
 *
 * Returns the result type, or NULL when this is not that take(): a list,
 * a map, a set and a task handle keep theirs, an object or an interface
 * that declares a method named take keeps it, and a type that is copied
 * implicitly has none (E0220 below). */
static Iron_Type *check_value_take(TypeCtx *ctx, Iron_MethodCallExpr *mc, Iron_Type *recv_t) {
    if (!recv_t || recv_t->kind == IRON_TYPE_ERROR || receiver_names_type(mc->object)) return NULL;
    Iron_Ident *id = mc->object->kind == IRON_NODE_IDENT ? (Iron_Ident *)mc->object : NULL;
    Iron_Symbol *sym = id ? (id->resolved_sym ? id->resolved_sym : tc_lookup(ctx, id->name)) : NULL;
    /* `if o != null { o.take() }`: the binding is the optional, and the
     * value moved out is the one the test found. */
    Iron_Type *declared = recv_t;
    bool not_null = false;
    Iron_Symbol *typed = id && id->name ? tc_lookup(ctx, id->name) : NULL;
    Iron_Type *written = typed && typed->type ? typed->type : sym ? sym->type : NULL;
    if (id && written && written->kind == IRON_TYPE_NULLABLE &&
        recv_t->kind != IRON_TYPE_NULLABLE && iron_type_equals(written->nullable.inner, recv_t)) {
        declared = written;
        not_null = true;
    }
    const Iron_Type *t = declared;
    const Iron_Type *named = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    /* A handle, a task handle, a list, a map and a set keep the take() (or
     * the lack of one) they have, also behind an optional and where a
     * null test narrowed it: `if xs != null { xs.take() }` empties xs. */
    if (!named) return NULL;
    if (named->kind == IRON_TYPE_RC || named->kind == IRON_TYPE_WEAK_RC ||
        named->kind == IRON_TYPE_PTR || named->kind == IRON_TYPE_GENERIC_PARAM)
        return NULL;
    if (is_task_handle(named) || hash_container_kind(named)) return NULL;
    if (named->kind == IRON_TYPE_ARRAY && named->array.size < 0 && !named->array.is_bounded)
        return NULL;
    if (named && named->kind == IRON_TYPE_OBJECT && named->object.decl &&
        object_declares_method(ctx, named->object.decl->name, "take"))
        return NULL;
    if (named && named->kind == IRON_TYPE_INTERFACE && named->interface.decl) {
        Iron_InterfaceDecl *idl = named->interface.decl;
        for (int i = 0; i < idl->method_count; i++) {
            Iron_FuncDecl *sig = (Iron_FuncDecl *)idl->method_sigs[i];
            if (sig && sig->name && strcmp(sig->name, "take") == 0) return NULL;
        }
    }
    if (!never_copied_implicitly(t)) return NULL;

    if (!is_lvalue_expression(mc->object)) {
        take_source_error(ctx, mc, "it is not a place: the value is already a fresh one",
                          "use the value itself");
        return recv_t;
    }
    if (id && !not_null && id->name && narrowing_get(ctx, id->name)) {
        take_source_error(ctx, mc, "here it is a view of the value, narrowed by `is`",
                          "take it outside the type test");
        return recv_t;
    }

    /* A local binding of this function, or nothing: only there can the
     * checker say on every path whether the value is still in the place. */
    char why[256];
    if (runtime_resource_object(t)) {
        snprintf(why, sizeof(why), "a %s is a resource of the runtime and stays where it was made",
                 t->object.decl->name);
        take_source_error(ctx, mc, why, "construct it where it is kept, or share it with `shared`");
        return recv_t;
    }
    if (!id) {
        bool element = mc->object->kind == IRON_NODE_INDEX;
        snprintf(why, sizeof(why), "take() moves a value out of a local binding, and a%s has no "
                 "way to say that its value is gone", element ? "n element" : " field");
        take_source_error(ctx, mc, why, element
                          ? "move the element out with remove() or pop(), or write a copy"
                          : "take the whole binding, or write a copy");
        return recv_t;
    }
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (id->name && strcmp(id->name, "self") == 0) {
        take_source_error(ctx, mc, "a method does not own its receiver", NULL);
        return recv_t;
    }
    if (sym && sym->sym_kind == IRON_SYM_PARAM) {
        char help[320];
        snprintf(help, sizeof(help), "write %s.copy() for a value of your own", id->name);
        take_source_error(ctx, mc, "a parameter is lent by the caller, which still owns the value and drops it",
                          iron_arena_strdup(ctx->arena, help, strlen(help)));
        return recv_t;
    }
    bool local = sym && sym->sym_kind == IRON_SYM_VARIABLE && d &&
                 ((d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
                   ((const Iron_ValDecl *)d)->binding_count == 0) ||
                  (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global));
    if (!local) {
        bool global = d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                            (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global));
        if (global)
            take_source_error(ctx, mc, "a global is reachable from every function, so none can end it",
                              "write a copy");
        else if (d && d->kind == IRON_NODE_VAL_DECL)
            take_source_error(ctx, mc, "a binding of a destructuring `val` cannot be moved",
                              "bind the part to a `val` of its own where it is made");
        else
            take_source_error(ctx, mc, "it views a value that something else owns (a loop variable, a match payload)",
                              "write a copy, or move the value out of its owner");
        return recv_t;
    }
    (void)iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "take()", "consume");
    mc->moves_binding = true;
    if (ctx->program) ctx->program->has_binding_take = true;
    return recv_t;
}

/* ── The methods of Result[T, E] (#1868) ─────────────────────────────────
 *
 * An enum declares no methods (manual 5.6). The prelude's Result is the
 * one exception a program sees: `r.is_ok()`, `r.is_err()`,
 * `r.value_or(default)` and `r.expect(message)` are calls of the generic
 * functions stdlib/result.iron declares for them, with the receiver as
 * the first argument. The method call is rewritten into that call here, so
 * every later pass sees an ordinary call of a generic function. */
static const struct {
    const char *method, *func;
    const char *void_func;   /* for a Result[Void, E], whose T no generic function binds */
    int args;
    bool copies_value;
} k_result_methods[] = {
    { "is_ok",    "__result_is_ok",    "__result_void_is_ok",  0, false },
    { "is_err",   "__result_is_err",   "__result_void_is_err", 0, false },
    { "value_or", "__result_value_or", NULL,                   1, true  },
    { "expect",   "__result_expect",   "__result_void_expect", 1, true  },
};
#define RESULT_METHOD_COUNT ((int)(sizeof(k_result_methods) / sizeof(k_result_methods[0])))
#define RESULT_METHODS_HELP "a Result has is_ok(), is_err(), value_or(default) and " \
                            "expect(message); use `match` for anything else"

/* Is `t` the prelude's Result[T, E]? A program cannot declare another
 * type of that name (E0201). */
static bool is_prelude_result(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !t->enu.decl->name) return false;
    if (strcmp(t->enu.decl->name, "Result") != 0 || t->enu.decl->generic_param_count != 2)
        return false;
    return iron_stdlib_origin_classify(t->enu.decl->span.filename) != 0;
}

static Iron_Type *check_expr(TypeCtx *ctx, Iron_Node *node);

/* The error type of a function result that is a Result, else NULL. */
static Iron_Type *result_error_type(const Iron_Type *t) {
    return is_prelude_result(t) && t->enu.type_arg_count == 2 ? t->enu.type_args[1] : NULL;
}

/* `try expr` (#2037). The operand is a Result[T, E]; the value is the T of
 * its Ok. On an Err the enclosing function returns that Err, so it must
 * return a Result with the same E. "Enclosing function" is the innermost
 * function value: a lambda, not the function the lambda is written in. */
static Iron_Type *check_try(TypeCtx *ctx, Iron_UnaryExpr *ue) {
    Iron_Type *bad = iron_type_make_primitive(IRON_TYPE_ERROR);
    /* The receiver of a call or field read under the 'try', taken before
     * the check rewrites a Result method into a prelude call. */
    const Iron_Node *recv = NULL;
    if (ue->operand && ue->operand->kind == IRON_NODE_METHOD_CALL)
        recv = ((const Iron_MethodCallExpr *)ue->operand)->object;
    else if (ue->operand && ue->operand->kind == IRON_NODE_FIELD_ACCESS)
        recv = ((const Iron_FieldAccess *)ue->operand)->object;
    const Iron_Node *saved_recv = ctx->try_chain_recv;
    ctx->try_chain_recv = recv;
    Iron_Type *ot = check_expr(ctx, ue->operand);
    ctx->try_chain_recv = saved_recv;
    if (!ot || ot->kind == IRON_TYPE_ERROR) return bad;
    char msg[512], help[512];
    if (ot->kind == IRON_TYPE_NULLABLE) {
        snprintf(msg, sizeof(msg), "'try' takes a Result, and this is an optional '%s'",
                 iron_type_to_string(ot, ctx->arena));
        emit_error(ctx, IRON_ERR_TRY_OPTIONAL, ue->span, msg,
                   "a missing value is not an error: test it with `if x != null { ... }`, "
                   "or return early with `if x == null { return ... }`");
        return bad;
    }
    Iron_Type *E = result_error_type(ot);
    if (!E) {
        snprintf(msg, sizeof(msg), "'try' takes a Result, got '%s'",
                 iron_type_to_string(ot, ctx->arena));
        emit_error(ctx, IRON_ERR_TRY_NOT_RESULT, ue->span, msg,
                   "'try' gives the value of an Ok and returns an Err to the caller; "
                   "remove it from a value that cannot fail");
        return bad;
    }
    Iron_Type *T = ot->enu.type_args[0];
    Iron_Type *value = T ? T : bad;
    const char *fn = ctx->try_fn_name;
    const char *handle = "handle the failure here with `match`, or stop the program "
                         "with `.expect(\"message\")`";
    if (ctx->defer_depth > 0) {
        emit_error(ctx, IRON_ERR_TRY_IN_DEFER, ue->span,
                   "'try' inside a defer body",
                   "a defer body runs while its scope exits and cannot return an error; "
                   "`match` on the Result in the defer body");
        return value;
    }
    if (ctx->return_target == RETURN_FROM_ITERATION) {
        snprintf(msg, sizeof(msg), "'try' in a parallel for body: an iteration cannot return "
                 "an error%s%s%s", fn ? " to '" : "", fn ? fn : "", fn ? "'" : "");
        emit_error(ctx, IRON_ERR_TRY_NO_RESULT_RETURN, ue->span, msg,
                   "`match` on the Result in the body; to stop on the first failure, "
                   "use an ordinary `for`");
        return value;
    }
    if (ctx->return_target == RETURN_TO_SPAWN) {
        snprintf(msg, sizeof(msg), "'try' in a spawn body would end the task, not return "
                 "an error%s%s%s", fn ? " from '" : "", fn ? fn : "", fn ? "'" : "");
        emit_error(ctx, IRON_ERR_TRY_NO_RESULT_RETURN, ue->span, msg,
                   "return the Result from the task (`return f()`) and write "
                   "`try await handle` where the task is awaited");
        return value;
    }
    if (!ctx->try_in_lambda && (ctx->in_init_method || ctx->in_drop_method || ctx->in_copy_method)) {
        snprintf(msg, sizeof(msg), "'try' in %s body, which returns nothing",
                 ctx->in_init_method ? "an init" : ctx->in_drop_method ? "a drop" : "a copy");
        emit_error(ctx, IRON_ERR_TRY_NO_RESULT_RETURN, ue->span, msg, handle);
        return value;
    }
    if (!fn) {
        emit_error(ctx, IRON_ERR_TRY_NO_RESULT_RETURN, ue->span,
                   "'try' outside a function: there is no caller to return the error to",
                   handle);
        return value;
    }
    if (!ctx->try_in_lambda && strcmp(fn, "main") == 0 && !ctx->current_method_type) {
        emit_error(ctx, IRON_ERR_TRY_NO_RESULT_RETURN, ue->span,
                   "'try' in main: main has no caller to return the error to", handle);
        return value;
    }
    Iron_Type *rt = ctx->current_return_type;
    Iron_Type *RE = result_error_type(rt);
    /* The function around a lambda is what the programmer may have meant. */
    Iron_Type *outer_E = ctx->try_in_lambda ? result_error_type(ctx->try_outer_return) : NULL;
    if (!RE) {
        if (ctx->try_in_lambda) {
            snprintf(msg, sizeof(msg), "'try' in a lambda that %s%s%s: 'try' returns the "
                     "error from the innermost function, here the lambda%s%s%s",
                     rt ? "returns '" : "returns nothing",
                     rt ? iron_type_to_string(rt, ctx->arena) : "", rt ? "'" : "",
                     outer_E ? ", not from '" : "", outer_E ? fn : "", outer_E ? "'" : "");
            snprintf(help, sizeof(help), "give the lambda the result type `-> Result[T, %s]`, "
                     "or `match` on the Result in the lambda",
                     iron_type_to_string(E, ctx->arena));
        } else {
            snprintf(msg, sizeof(msg), "'try' in '%s', which %s%s%s: the enclosing function "
                     "must return a Result to pass the error on", fn,
                     rt ? "returns '" : "returns nothing",
                     rt ? iron_type_to_string(rt, ctx->arena) : "", rt ? "'" : "");
            snprintf(help, sizeof(help), "declare `-> Result[T, %s]` on '%s', or %s",
                     iron_type_to_string(E, ctx->arena), fn, handle);
        }
        emit_error(ctx, IRON_ERR_TRY_NO_RESULT_RETURN, ue->span,
                   iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                   iron_arena_strdup(ctx->arena, help, strlen(help)));
        return value;
    }
    if (E->kind != IRON_TYPE_ERROR && RE->kind != IRON_TYPE_ERROR && !iron_type_equals(E, RE)) {
        snprintf(msg, sizeof(msg), "'try' on a '%s' in %s%s%s, which returns '%s': the error "
                 "types '%s' and '%s' differ%s",
                 iron_type_to_string(ot, ctx->arena),
                 ctx->try_in_lambda ? "a lambda" : "'", ctx->try_in_lambda ? "" : fn,
                 ctx->try_in_lambda ? "" : "'",
                 iron_type_to_string(rt, ctx->arena),
                 iron_type_to_string(E, ctx->arena), iron_type_to_string(RE, ctx->arena),
                 outer_E && iron_type_equals(E, outer_E)
                     ? " ('try' returns from the innermost function, here the lambda)" : "");
        snprintf(help, sizeof(help), "'try' returns the Err as it is; `match` on the Result "
                 "and return `Result.Err(...)` with a '%s' built from the '%s'",
                 iron_type_to_string(RE, ctx->arena), iron_type_to_string(E, ctx->arena));
        emit_error(ctx, IRON_ERR_TRY_ERROR_TYPE, ue->span,
                   iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                   iron_arena_strdup(ctx->arena, help, strlen(help)));
    }
    return value;
}

/* `mc` is a method call on a Result: rewrite the node in place into the
 * call of the prelude function. Returns false, with the error reported,
 * when the method is not one of a Result or cannot be used on this one;
 * the caller then types the call as an error. */
static bool rewrite_result_method(TypeCtx *ctx, Iron_Node *node, Iron_Type *recv) {
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
    int which = -1;
    for (int i = 0; i < RESULT_METHOD_COUNT; i++)
        if (strcmp(mc->method, k_result_methods[i].method) == 0) which = i;
    if (which < 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "no method '%s' on a Result", mc->method);
        emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                   ctx->try_chain_recv && ctx->try_chain_recv == mc->object
                       ? "'try' takes everything after it, up to the next operator, so this "
                         "method is called on the Result: to call it on the value of the Ok, "
                         "put the 'try' in parentheses, as in `(try f()).len()`"
                       : RESULT_METHODS_HELP);
        return false;
    }
    if (mc->arg_count != k_result_methods[which].args) {
        char msg[256];
        snprintf(msg, sizeof(msg), "'%s' expects %d argument(s), got %d", mc->method,
                 k_result_methods[which].args, mc->arg_count);
        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
        return false;
    }
    Iron_Type *T = recv->enu.type_arg_count == 2 ? recv->enu.type_args[0] : NULL;
    const char *func = k_result_methods[which].func;
    if (T && T->kind == IRON_TYPE_VOID && k_result_methods[which].void_func) {
        func = k_result_methods[which].void_func;
    } else if (k_result_methods[which].copies_value && T) {
        /* value_or and expect hand out the value of a Result that keeps
         * its own: a copy. What is never copied implicitly is read in
         * place by a `match`, which lends it. */
        char msg[256];
        if (T->kind == IRON_TYPE_VOID) {
            snprintf(msg, sizeof(msg), "'%s' on a Result[Void, E]: there is no value to return",
                     mc->method);
            emit_error(ctx, IRON_ERR_VOID_POSITION, mc->span, msg,
                       "test it with is_ok() or is_err(), stop on failure with expect(message), "
                       "or `match` on it");
            return false;
        }
        const Iron_Type *nc = iron_type_held_nocopy_part(T);
        if (nc) {
            char op[32];
            snprintf(op, sizeof(op), "%s()", mc->method);
            iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, false, nc,
                               iron_arena_strdup(ctx->arena, op, strlen(op)),
                               "`match` on the Result and use the value in the Ok arm, which lends it");
            return false;
        }
        else if (iron_type_owns_list(T) || iron_type_held_interface(T)) {
            snprintf(msg, sizeof(msg),
                     "'%s' would copy the value of a %s, which holds %s", mc->method,
                     iron_type_to_string(recv, ctx->arena),
                     iron_type_owns_list(T) ? "a list or a table" : "an interface value");
            emit_error(ctx, IRON_ERR_LIST_IMPLICIT_COPY, mc->span, msg,
                       "`match` on the Result and use the value in the Ok arm, which lends it; "
                       "write .copy() there for a copy of your own");
            return false;
        }
    }
    Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, func);
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_FUNC_DECL) return false;

    Iron_Ident *callee = ARENA_ALLOC(ctx->arena, Iron_Ident);
    if (!callee) return false;
    memset(callee, 0, sizeof(*callee));
    callee->span = mc->span;
    callee->kind = IRON_NODE_IDENT;
    callee->name = func;
    callee->result_method = k_result_methods[which].method;
    callee->resolved_sym = sym;

    int argc = mc->arg_count + 1;
    Iron_Node **args = (Iron_Node **)iron_arena_alloc(ctx->arena, sizeof(Iron_Node *) * (size_t)argc,
                                                      _Alignof(Iron_Node *));
    if (!args) return false;
    args[0] = mc->object;
    for (int i = 0; i < mc->arg_count; i++) args[i + 1] = mc->args[i];

    _Static_assert(sizeof(Iron_CallExpr) <= sizeof(Iron_MethodCallExpr),
                   "a method call node is rewritten in place into a call node");
    Iron_Span span = mc->span;
    Iron_CallExpr *ce = (Iron_CallExpr *)node;
    memset(mc, 0, sizeof(*mc));
    ce->span = span;
    ce->kind = IRON_NODE_CALL;
    ce->callee = (Iron_Node *)callee;
    ce->args = args;
    ce->arg_count = argc;
    return true;
}

/* A call to a user generic function or a construction of a user generic
 * object (`f(x)`, `f[Int](x)`, `C[Int](x)`): request the instance and, once
 * it exists, point the callee at it so the call is checked as an ordinary
 * call. Returns false when the call is not generic. */
static bool redirect_generic_call(TypeCtx *ctx, Iron_CallExpr *ce, Iron_Type *expd) {
    if (!ctx->program || !ce->callee) return false;
    Iron_Node *base = ce->callee;
    Iron_Node *explicit_arg = NULL;
    Iron_Node **explicit_args = NULL;
    int explicit_count = 0;
    if (base->kind == IRON_NODE_INDEX) {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)base;
        explicit_arg = ix->index;
        explicit_args = ix->type_args;
        explicit_count = ix->type_arg_count;
        base = ix->object;
    }
    if (!base || base->kind != IRON_NODE_IDENT) return false;
    Iron_Ident *bid = (Iron_Ident *)base;
    Iron_Symbol *sym = bid->name ? iron_scope_lookup(ctx->global_scope, bid->name) : NULL;
    if (!sym || !sym->decl_node || !iron_generics_is_template(tc_objects(ctx), sym->decl_node))
        return false;
    Iron_Node *tmpl = sym->decl_node;
    if (tmpl->kind != IRON_NODE_FUNC_DECL && tmpl->kind != IRON_NODE_OBJECT_DECL) return false;

    Iron_Node **gps = tmpl->kind == IRON_NODE_FUNC_DECL
        ? ((Iron_FuncDecl *)tmpl)->generic_params : ((Iron_ObjectDecl *)tmpl)->generic_params;
    int ngp = tmpl->kind == IRON_NODE_FUNC_DECL
        ? ((Iron_FuncDecl *)tmpl)->generic_param_count
        : ((Iron_ObjectDecl *)tmpl)->generic_param_count;
    if (ngp <= 0 || ngp > 16) return false;
    Iron_Type *bind[16] = {0};

    if (explicit_args) {
        /* C[A, B](...): every type argument written out. */
        if (explicit_count != ngp) {
            char msg[256];
            snprintf(msg, sizeof(msg), "'%s' takes %d type argument(s), got %d",
                     bid->name, ngp, explicit_count);
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ce->span, msg, NULL);
            return false;
        }
        for (int i = 0; i < ngp; i++) {
            Iron_Node *ann = type_ann_from_expr(ctx, explicit_args[i]);
            bind[i] = ann ? resolve_type_annotation(ctx, ann) : NULL;
        }
    } else if (explicit_arg) {
        /* f[A](...) / C[A](...): a single explicit type argument. */
        Iron_Node *ann = type_ann_from_expr(ctx, explicit_arg);
        if (ann && ngp == 1) bind[0] = resolve_type_annotation(ctx, ann);
    } else if (tmpl->kind == IRON_NODE_FUNC_DECL) {
        /* f(...): infer from the argument types. */
        Iron_FuncDecl *fd = (Iron_FuncDecl *)tmpl;
        for (int i = 0; i < ce->arg_count && i < fd->param_count; i++) {
            Iron_Param *p = (Iron_Param *)fd->params[i];
            if (arg_waits_for_param(ctx, ce->args[i])) {
                if (p) unify_lambda_written_types(ctx, p->type_ann, ce->args[i], gps, ngp, bind);
                continue;
            }
            Iron_Type *at = check_expr(ctx, ce->args[i]);
            if (p) unify_generic(p->type_ann, at, gps, ngp, bind);
        }
    } else {
        infer_object_generic_args(ctx, (Iron_ObjectDecl *)tmpl, ce->args,
                                  ce->arg_count, bind);
    }
    /* What the arguments left open comes from the expected type (#626):
     * the function's return type against it, or an expected instance of
     * the object. Explicit type arguments are never replaced. */
    if (expd && !explicit_args && !explicit_arg) {
        if (tmpl->kind == IRON_NODE_FUNC_DECL) {
            /* A non-null value fits `T?`; the nullable expected type supplies
             * its inner type to omitted return type arguments (#626, #694). */
            Iron_Type *return_expd = expd->kind == IRON_TYPE_NULLABLE && expd->nullable.inner
                ? expd->nullable.inner : expd;
            unify_generic(((Iron_FuncDecl *)tmpl)->return_type, return_expd,
                          gps, ngp, bind);
        } else {
            prefer_expected_instance(ctx, tmpl, expd, ce->args, ce->arg_count, bind, ngp);
            bind_from_expected_instance(tmpl, expd, bind, ngp);
        }
    }
    for (int i = 0; i < ngp; i++) {
        if (!bind[i]) {
            if (any_arg_failed(ce->args, ce->arg_count)) return false;
            char msg[256];
            snprintf(msg, sizeof(msg), "cannot infer the type arguments of '%s'",
                     bid->name);
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ce->span, msg,
                       "write them explicitly, e.g. f[Int](x), or give the binding a type");
            return false;
        }
    }
    if (reject_void_binding(ctx, bind, ngp, ce->span)) return false;
    int errs_before = ctx->diags->error_count;
    check_generic_constraints(ctx, gps, ngp, bind, ngp, ce->span);
    if (ctx->diags->error_count != errs_before) return false;
    const char *mangled = iron_generics_request(tmpl, bind, ngp, ctx->arena);
    if (!mangled) return false;
    Iron_Symbol *isym = iron_scope_lookup(ctx->global_scope, mangled);
    if (!isym) return false;   /* cloned after this round; the round is redone */
    Iron_Ident *nid = ARENA_ALLOC(ctx->arena, Iron_Ident);
    if (!nid) return false;
    memset(nid, 0, sizeof(*nid));
    nid->kind = IRON_NODE_IDENT;
    nid->span = ce->callee->span;
    nid->name = mangled;
    nid->resolved_sym = isym;
    if (tmpl->kind == IRON_NODE_OBJECT_DECL && !explicit_args && !explicit_arg)
        ce->generic_callee = ce->callee;
    ce->callee = (Iron_Node *)nid;
    return true;
}

static Iron_Type *check_expr_impl(TypeCtx *ctx, Iron_Node *node);

/* A method call defers its empty list literal arguments to the check
 * against the parameter type; one that no path typed is checked here and
 * reports E0229. */
/* A construction or call of a generic whose type arguments are not written
 * (`Map()`, `Channel(4)`, `Stack()`, `empty()`): as a method argument it
 * waits for the parameter type when its own arguments leave a type parameter
 * open (#626, #688). */
static bool is_open_generic_construct(TypeCtx *ctx, Iron_Node *n) {
    const char *name = NULL;
    if (n && n->kind == IRON_NODE_CALL) {
        Iron_Node *cb = ((Iron_CallExpr *)n)->callee;
        if (cb && cb->kind == IRON_NODE_IDENT) name = ((Iron_Ident *)cb)->name;
    } else if (n && n->kind == IRON_NODE_CONSTRUCT &&
               ((Iron_ConstructExpr *)n)->generic_arg_count == 0) {
        name = ((Iron_ConstructExpr *)n)->type_name;
    }
    if (!name) return false;
    /* These containers never carry their omitted type arguments in their
     * constructor arguments. */
    if (strcmp(name, "Map") == 0 || strcmp(name, "Set") == 0 ||
        strcmp(name, "Channel") == 0)
        return true;
    Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, name);
    if (!sym || !sym->decl_node || !ctx->program ||
        !iron_generics_is_template(tc_objects(ctx), sym->decl_node))
        return false;

    Iron_Node *tmpl = sym->decl_node;
    if (tmpl->kind != IRON_NODE_FUNC_DECL && tmpl->kind != IRON_NODE_OBJECT_DECL)
        return false;
    Iron_Node **gps = tmpl->kind == IRON_NODE_FUNC_DECL
        ? ((Iron_FuncDecl *)tmpl)->generic_params
        : ((Iron_ObjectDecl *)tmpl)->generic_params;
    int ngp = tmpl->kind == IRON_NODE_FUNC_DECL
        ? ((Iron_FuncDecl *)tmpl)->generic_param_count
        : ((Iron_ObjectDecl *)tmpl)->generic_param_count;
    if (ngp <= 0 || ngp > 16) return false;

    Iron_Node **args = n->kind == IRON_NODE_CALL
        ? ((Iron_CallExpr *)n)->args : ((Iron_ConstructExpr *)n)->args;
    int argc = n->kind == IRON_NODE_CALL
        ? ((Iron_CallExpr *)n)->arg_count : ((Iron_ConstructExpr *)n)->arg_count;
    Iron_Type *bind[16] = {0};
    if (tmpl->kind == IRON_NODE_FUNC_DECL) {
        Iron_FuncDecl *fd = (Iron_FuncDecl *)tmpl;
        for (int i = 0; i < argc && i < fd->param_count; i++) {
            if (arg_waits_for_param(ctx, args[i])) continue;
            Iron_Type *at = check_expr(ctx, args[i]);
            Iron_Param *p = (Iron_Param *)fd->params[i];
            if (p) unify_generic(p->type_ann, at, gps, ngp, bind);
        }
    } else {
        infer_object_generic_args(ctx, (Iron_ObjectDecl *)tmpl, args, argc, bind);
    }
    for (int i = 0; i < ngp; i++)
        if (!bind[i]) return true;
    return false;
}

/* A list literal with no written type (`[a, b]`, not `[T; n]` or a
 * tuple): its type comes from the type it is checked against, as a
 * binding's annotation gives it (`[1, 2]` is an `[Int?]` where one is
 * expected, `[[1], []]` an `[[Int?]]`). */
static bool is_plain_list_literal(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_ARRAY_LIT) return false;
    const Iron_ArrayLit *al = (const Iron_ArrayLit *)n;
    return !al->type_ann && !al->size;
}

/* `shared [..]` with a plain list literal inside, or `weak null`: both
 * take their type from the type expected of them. So does a tuple literal
 * or an enum construct holding one of them or a plain list literal
 * (`Mb.So((shared [], 1))`, `Mb.So([])`, `([], 1)`): checked on its own
 * first, an empty list among its parts was E0229 although the parameter
 * gives it its type (#1256, #1300). A plain list literal alone is
 * is_plain_list_literal. */
static bool literal_part_takes_expected(const Iron_Node *n);
static bool value_takes_expected_type(const Iron_Node *n) {
    if (!n) return false;
    if (n->kind == IRON_NODE_RC)
        return is_plain_list_literal(((const Iron_RcExpr *)n)->inner);
    if (n->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *al = (const Iron_ArrayLit *)n;
        if (!al->type_ann || al->type_ann->kind != IRON_NODE_TYPE_ANNOTATION ||
            !((const Iron_TypeAnnotation *)al->type_ann)->is_tuple)
            return false;
        for (int i = 0; i < al->element_count; i++)
            if (literal_part_takes_expected(al->elements[i])) return true;
        return false;
    }
    if (n->kind == IRON_NODE_ENUM_CONSTRUCT) {
        const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)n;
        for (int i = 0; ec->args && i < ec->arg_count; i++)
            if (literal_part_takes_expected(ec->args[i])) return true;
        return false;
    }
    return n->kind == IRON_NODE_WEAK_RC_NULL &&
           !((const Iron_WeakRcNullExpr *)n)->is_alloc_form;
}

static bool literal_part_takes_expected(const Iron_Node *n) {
    return is_plain_list_literal(n) || value_takes_expected_type(n);
}

/* A lambda that leaves out a parameter type or its return type
 * (`func(x) { return x * 2 }`): they come from the function type of the
 * parameter it is passed to (3.7). */
static bool lambda_omits_types(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_LAMBDA) return false;
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
    if (!le->return_type) return true;
    for (int i = 0; i < le->param_count; i++)
        if (le->params[i] && !((Iron_Param *)le->params[i])->type_ann) return true;
    return false;
}

/* What a lambda that waits for its parameter type (lambda_omits_types)
 * tells a generic call's inference: the types it writes, matched against
 * the parameter's function type (`func(x) -> Int { ... }` for a
 * `func(Int) -> U` binds U). */
static void unify_lambda_written_types(TypeCtx *ctx, Iron_Node *ann, Iron_Node *arg,
                                       Iron_Node **gps, int ngp, Iron_Type **bind) {
    if (!ann || ann->kind != IRON_NODE_TYPE_ANNOTATION || !arg ||
        arg->kind != IRON_NODE_LAMBDA)
        return;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann;
    Iron_LambdaExpr *le = (Iron_LambdaExpr *)arg;
    if (!ta->is_func || ta->func_param_count != le->param_count) return;
    for (int i = 0; i < le->param_count; i++) {
        Iron_Param *lp = (Iron_Param *)le->params[i];
        if (lp && lp->type_ann && ta->func_params[i])
            unify_generic(ta->func_params[i], resolve_type_annotation(ctx, lp->type_ann),
                          gps, ngp, bind);
    }
    if (le->return_type && ta->func_return)
        unify_generic(ta->func_return, resolve_type_annotation(ctx, le->return_type),
                      gps, ngp, bind);
}

/* A method argument that waits for the parameter type: an open generic
 * construction or call, alone or inside a tuple literal, an enum payload
 * or an `rc` (`b.put((Map(), null))`, `b.set(Opt.Some(Set()))`), and a
 * lambda that leaves out its types. */
static bool arg_waits_for_param(TypeCtx *ctx, Iron_Node *n) {
    if (!n) return false;
    if (lambda_omits_types(n)) return true;
    if (n->kind == IRON_NODE_ARRAY_LIT) {
        Iron_ArrayLit *al = (Iron_ArrayLit *)n;
        if (!al->type_ann || al->type_ann->kind != IRON_NODE_TYPE_ANNOTATION ||
            !((Iron_TypeAnnotation *)al->type_ann)->is_tuple)
            return false;
        for (int i = 0; i < al->element_count; i++)
            if (arg_waits_for_param(ctx, al->elements[i])) return true;
        return false;
    }
    if (n->kind == IRON_NODE_ENUM_CONSTRUCT) {
        Iron_EnumConstruct *ec = (Iron_EnumConstruct *)n;
        for (int i = 0; ec->args && i < ec->arg_count; i++)
            if (arg_waits_for_param(ctx, ec->args[i])) return true;
        return false;
    }
    if (n->kind == IRON_NODE_RC)
        return arg_waits_for_param(ctx, ((Iron_RcExpr *)n)->inner);
    return is_open_generic_construct(ctx, n);
}

/* Does `t` mention Void anywhere? */
static bool type_mentions_void(const Iron_Type *t, int depth) {
    if (!t || depth > 24) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_VOID:     return true;
        case IRON_TYPE_ARRAY:    return type_mentions_void(t->array.elem, depth + 1);
        case IRON_TYPE_NULLABLE: return type_mentions_void(t->nullable.inner, depth + 1);
        case IRON_TYPE_RC:       return type_mentions_void(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_mentions_void(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_VIEW:     return type_mentions_void(t->view.elem, depth + 1);
        case IRON_TYPE_PTR:      return type_mentions_void(t->ptr.pointee, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_mentions_void(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                if (type_mentions_void(t->func.param_types[i], depth + 1)) return true;
            return type_mentions_void(t->func.return_type, depth + 1);
        case IRON_TYPE_OBJECT:
            return type_mentions_void(t->object.elem, depth + 1) ||
                   type_mentions_void(t->object.elem2, depth + 1);
        case IRON_TYPE_ENUM:
            for (int i = 0; t->enu.type_args && i < t->enu.type_arg_count; i++)
                if (type_mentions_void(t->enu.type_args[i], depth + 1)) return true;
            return false;
        default:
            return false;
    }
}

/* Does an argument of the call `node` have a type that mentions Void (a
 * function that returns nothing, an enum with a Void type argument)? That
 * is how a type parameter of the callee becomes Void. */
static bool void_from_argument(const Iron_Node *node) {
    Iron_Node **args = NULL;
    int n = 0;
    switch ((int)node->kind) {
        case IRON_NODE_CALL:
            args = ((const Iron_CallExpr *)node)->args;
            n = ((const Iron_CallExpr *)node)->arg_count;
            break;
        case IRON_NODE_METHOD_CALL:
            args = ((const Iron_MethodCallExpr *)node)->args;
            n = ((const Iron_MethodCallExpr *)node)->arg_count;
            break;
        case IRON_NODE_CONSTRUCT:
            args = ((const Iron_ConstructExpr *)node)->args;
            n = ((const Iron_ConstructExpr *)node)->arg_count;
            break;
        case IRON_NODE_ENUM_CONSTRUCT:
            args = ((const Iron_EnumConstruct *)node)->args;
            n = ((const Iron_EnumConstruct *)node)->arg_count;
            break;
        default:
            return false;
    }
    for (int i = 0; args && i < n; i++) {
        const Iron_Type *at = args[i] ? ((const Iron_ExprNode *)args[i])->resolved_type : NULL;
        if (type_mentions_void(at, 0)) return true;
    }
    return false;
}

/* The expressions that make a value no declaration gave a type to. */
static bool is_void_source(const Iron_Node *node) {
    switch ((int)node->kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_AWAIT:
        case IRON_NODE_ARRAY_LIT: case IRON_NODE_CONSTRUCT: case IRON_NODE_ENUM_CONSTRUCT:
            return true;
        /* `try e` on a Result[Void, E] gives nothing. */
        case IRON_NODE_UNARY:
            return (int)((const Iron_UnaryExpr *)node)->op == IRON_TOK_TRY;
        default:
            return false;
    }
}

static Iron_Type *check_expr(TypeCtx *ctx, Iron_Node *node) {
    /* Read before the operands are checked: a lambda among them has
     * statements of its own. */
    bool is_stmt = node && (ctx->stmt_expr == node || ctx->void_receiver == node);
    Iron_Type *t = check_expr_impl(ctx, node);
    /* A value match among the arguments was moved in front of this call's
     * statement and may change the receiver (match_value.c). Program order
     * holds when the method works on the receiver where it lives; a
     * receiver passed by value was to be read before the match. */
    if (node && node->kind == IRON_NODE_METHOD_CALL &&
        ((Iron_MethodCallExpr *)node)->receiver_before_match) {
        Iron_Node *recv = ((Iron_MethodCallExpr *)node)->object;
        Iron_Type *rt = recv ? ((Iron_ExprNode *)recv)->resolved_type : NULL;
        Iron_Symbol *rs = recv && recv->kind == IRON_NODE_IDENT
            ? ((Iron_Ident *)recv)->resolved_sym : NULL;
        bool is_value = !rs || rs->sym_kind == IRON_SYM_VARIABLE || rs->sym_kind == IRON_SYM_PARAM;
        if (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
        if (is_value && rt && rt->kind != IRON_TYPE_OBJECT && rt->kind != IRON_TYPE_ARRAY &&
            rt->kind != IRON_TYPE_INTERFACE && rt->kind != IRON_TYPE_RC &&
            rt->kind != IRON_TYPE_PTR && rt->kind != IRON_TYPE_ERROR)
            emit_error(ctx, IRON_ERR_MATCH_VALUE_ORDER, recv->span,
                       "this is evaluated before the match in the same statement, and the "
                       "match may change it",
                       "bind it to a `val` before this statement, or bind the value of the "
                       "match first: `val m = match ...`");
    }
    /* Void where no annotation names it (E0388). Only where the value is
     * made: a name or a field has its type from a declaration. */
    if (node && t && is_void_source(node)) {
        /* A call that returns nothing, anywhere but as a statement: an
         * operand, an argument, an element, the value of a binding. */
        if (t->kind == IRON_TYPE_VOID) {
            if (!is_stmt) {
                report_void(ctx, node->span,
                            node->kind == IRON_NODE_UNARY ? VOID_HELP_TRY : VOID_HELP_VALUE);
                t = iron_type_make_primitive(IRON_TYPE_ERROR);
                ((Iron_ExprNode *)node)->resolved_type = t;
            }
        }
        /* A type with Void where a value is held, made here: the result
         * of a generic whose type parameter an argument bound to Void
         * (`xs.map(log)` for a `log` that returns nothing is a list of
         * Void). A type that has it from a declaration is reported there,
         * not at each use. */
        else if (t->kind != IRON_TYPE_ERROR && has_void_position(t, 0) &&
                 void_from_argument(node)) {
            report_void(ctx, node->span, VOID_HELP_INFER);
            t = iron_type_make_primitive(IRON_TYPE_ERROR);
        }
    }
    if (node && node->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
        for (int i = 0; i < mc->arg_count; i++) {
            Iron_Node *a = mc->args[i];
            if (is_plain_list_literal(a) && !((Iron_ArrayLit *)a)->resolved_type)
                check_expr_impl(ctx, a);
            else if (a && !((Iron_ExprNode *)a)->resolved_type &&
                     (arg_waits_for_param(ctx, a) || value_takes_expected_type(a)))
                check_expr_impl(ctx, a);
        }
    }
    return t;
}

/* A call of a generic method on a receiver of object type `type_name`
 * (`x.m(...)`, `x.m[A](...)`, also `make().m(...)`): point the call at the
 * instance method. Returns 0 when the method is not generic, 1 when the
 * call now names the instance, -1 when the instance does not exist yet
 * (cloned after this round) or the type arguments cannot be inferred. */
static int redirect_generic_method(TypeCtx *ctx, Iron_MethodCallExpr *mc,
                                   const char *type_name_mc) {
    if (!ctx->program || !mc->method) return 0;
    Iron_MethodDecl *gmd = NULL;
    int cand_n = 0;
    Iron_MethodDecl **cands =
        iron_method_index_methods(tc_methods(ctx), type_name_mc, mc->method, &cand_n);
    for (int i = 0; i < cand_n && !gmd; i++) {
        Iron_MethodDecl *md = cands[i];
        if (md->generic_param_count > 0 &&
            iron_generics_is_template(tc_objects(ctx), (Iron_Node *)md))
            gmd = md;
    }
    if (!gmd) return 0;
    int ngp = gmd->generic_param_count;
    Iron_Type *bind[16] = {0};
    if (ngp <= 16 && mc->generic_arg_count == ngp) {
        for (int gi = 0; gi < ngp; gi++)
            bind[gi] = resolve_type_annotation(ctx, mc->generic_args[gi]);
    } else if (ngp <= 16) {
        /* params[0] is the synthesized self receiver. */
        int off = (gmd->param_count > mc->arg_count) ? 1 : 0;
        for (int ai = 0; ai < mc->arg_count; ai++) {
            Iron_Node *ann = ai + off < gmd->param_count && gmd->params[ai + off]
                ? ((Iron_Param *)gmd->params[ai + off])->type_ann : NULL;
            Iron_Type *at = ((Iron_ExprNode *)mc->args[ai])->resolved_type;
            if (!at && lambda_omits_types(mc->args[ai])) {
                unify_lambda_written_types(ctx, ann, mc->args[ai],
                                           gmd->generic_params, ngp, bind);
                continue;
            }
            if (!at) at = check_expr(ctx, mc->args[ai]);
            if (ann) unify_generic(ann, at, gmd->generic_params, ngp, bind);
        }
    }
    bool all = ngp <= 16;
    for (int gi = 0; gi < ngp && all; gi++) if (!bind[gi]) all = false;
    if (all) check_generic_constraints(ctx, gmd->generic_params, ngp, bind, ngp, mc->span);
    if (all && reject_void_binding(ctx, bind, ngp, mc->span)) return -1;
    const char *gm = all
        ? iron_generics_request((Iron_Node *)gmd, bind, ngp, ctx->arena)
        : NULL;
    bool inst_exists = gm && iron_method_index_find(tc_methods(ctx), type_name_mc, gm, NULL);
    if (!all) {
        char msg[256];
        snprintf(msg, sizeof(msg), "cannot infer the type arguments of '%s.%s'",
                 type_name_mc, mc->method);
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, msg,
                   "write them explicitly, e.g. x.m[Int](y)");
    }
    if (!inst_exists) return -1;
    mc->method = gm;
    mc->generic_args = NULL;
    mc->generic_arg_count = 0;
    return 1;
}

static Iron_Type *check_expr_impl(TypeCtx *ctx, Iron_Node *node) {
    if (!node) return iron_type_make_primitive(IRON_TYPE_VOID);
    /* HARD-05: cancel poll at recursive expression walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) {
        return iron_type_make_primitive(IRON_TYPE_VOID);
    }

    Iron_Type *result = NULL;

    switch ((int)(node->kind)) {
        case IRON_NODE_INT_LIT: {
            Iron_IntLit *n = (Iron_IntLit *)node;
            bool negated = ctx->int_lit_negated;
            ctx->int_lit_negated = false;
            result = iron_type_make_primitive(IRON_TYPE_INT);
            n->resolved_type = result;
            /* An Int literal past 64 bits used to saturate silently to the
             * largest Int. `-9223372036854775808` is the smallest Int. */
            if (n->value) {
                errno = 0;
                (void)strtoll(n->value, NULL, 10);
                if (errno == ERANGE) {
                    const char *d = n->value;
                    while (*d == '0' && d[1]) d++;
                    errno = 0;
                    (void)strtoull(n->value, NULL, 10);
                    if (!negated && errno == 0) {
                        /* Above the largest Int, within 64 bits: valid where
                         * the literal takes UInt64 or UInt (manual 1.4);
                         * reported after checking if it never does. */
                        n->exceeds_int = true;
                    } else if (!(negated && strcmp(d, "9223372036854775808") == 0)) {
                        char msg[160];
                        snprintf(msg, sizeof(msg),
                                 "literal %s does not fit in Int "
                                 "(-9223372036854775808..9223372036854775807)", n->value);
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH_LITERAL, n->span, msg, NULL);
                    }
                }
            }
            break;
        }

        case IRON_NODE_FLOAT_LIT: {
            Iron_FloatLit *n = (Iron_FloatLit *)node;
            result = iron_type_make_primitive(IRON_TYPE_FLOAT);
            n->resolved_type = result;
            break;
        }

        case IRON_NODE_BOOL_LIT: {
            Iron_BoolLit *n = (Iron_BoolLit *)node;
            result = iron_type_make_primitive(IRON_TYPE_BOOL);
            n->resolved_type = result;
            break;
        }

        case IRON_NODE_STRING_LIT: {
            Iron_StringLit *n = (Iron_StringLit *)node;
            result = iron_type_make_primitive(IRON_TYPE_STRING);
            n->resolved_type = result;
            break;
        }

        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *n = (Iron_InterpString *)node;
            for (int i = 0; i < n->part_count; i++) {
                reject_type_as_value(ctx, n->parts[i]);
                Iron_Type *part_type = check_expr(ctx, n->parts[i]);
                if (reject_opaque_access(ctx, part_type, n->parts[i]->span)) continue;
                /* Skip string literals -- they are always stringifiable */
                if (n->parts[i]->kind == IRON_NODE_STRING_LIT || !part_type ||
                    part_type->kind == IRON_TYPE_ERROR)
                    continue;
                /* An object (or an rc to one) with to_string() is
                 * interpolated through that method: the part becomes the
                 * call, so the rest of the pipeline sees a String. */
                Iron_Type *obj_t = part_type->kind == IRON_TYPE_RC ? part_type->rc.inner : part_type;
                if (obj_t && obj_t->kind == IRON_TYPE_OBJECT && is_stringifiable(ctx, obj_t)) {
                    /* Interpolation reads the value: to_string() has to be
                     * readonly (or pure), or a `val` could not be printed. */
                    Iron_MethodDecl *ts_md = iron_method_index_find(
                        tc_methods(ctx), obj_t->object.decl->name, "to_string", NULL);
                    if (ts_md && !ts_md->is_readonly && !ts_md->is_pure) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "'%s'.to_string() must be readonly to be interpolated",
                                 obj_t->object.decl->name);
                        emit_error(ctx, IRON_ERR_NOT_STRINGABLE, n->parts[i]->span, msg,
                                   "declare it as `readonly func to_string() -> String`");
                        continue;
                    }
                    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)iron_arena_alloc(
                        ctx->arena, sizeof(Iron_MethodCallExpr), _Alignof(Iron_MethodCallExpr));
                    if (!mc) iron_oom_abort("typecheck.c:interp to_string");
                    memset(mc, 0, sizeof *mc);
                    mc->kind = IRON_NODE_METHOD_CALL;
                    mc->span = n->parts[i]->span;
                    mc->object = n->parts[i];
                    mc->method = "to_string";
                    n->parts[i] = (Iron_Node *)mc;
                    Iron_Type *st = check_expr(ctx, (Iron_Node *)mc);
                    if (st && st->kind != IRON_TYPE_STRING && st->kind != IRON_TYPE_ERROR) {
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span,
                                   "to_string() must return String to be used in interpolation", NULL);
                    }
                    continue;
                }
                /* A T? of such an object (#451) prints "null" or the
                 * to_string() text: hir_to_lir lowers the part to a null
                 * test around the call. */
                Iron_Type *opt_obj = part_type->kind == IRON_TYPE_NULLABLE ? part_type->nullable.inner : NULL;
                if (opt_obj && opt_obj->kind == IRON_TYPE_RC) opt_obj = opt_obj->rc.inner;
                if (opt_obj && opt_obj->kind == IRON_TYPE_OBJECT && opt_obj->object.decl &&
                    is_stringifiable(ctx, opt_obj)) {
                    const char *on = opt_obj->object.decl->name;
                    Iron_MethodDecl *ts_md =
                        iron_method_index_find(tc_methods(ctx), on, "to_string", NULL);
                    if (ts_md && !ts_md->is_readonly && !ts_md->is_pure) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "'%s'.to_string() must be readonly to be interpolated",
                                 on);
                        emit_error(ctx, IRON_ERR_NOT_STRINGABLE, n->parts[i]->span, msg,
                                   "declare it as `readonly func to_string() -> String`");
                        continue;
                    }
                    bool returns_string = false;
                    if (ts_md && ts_md->resolved_return_type)
                        returns_string = ts_md->resolved_return_type->kind == IRON_TYPE_STRING;
                    else if (ts_md && ts_md->return_type &&
                             ts_md->return_type->kind == IRON_NODE_TYPE_ANNOTATION) {
                        Iron_TypeAnnotation *rta = (Iron_TypeAnnotation *)ts_md->return_type;
                        returns_string = rta->name && strcmp(rta->name, "String") == 0 &&
                                         !rta->is_nullable && !rta->is_array;
                    }
                    if (!returns_string)
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, n->parts[i]->span,
                                   "to_string() must return String to be used in interpolation", NULL);
                    continue;
                }
                if (!is_stringifiable(ctx, part_type)) {
                    char msg[256];
                    const char *ts = iron_type_to_string(part_type, ctx->arena);
                    snprintf(msg, sizeof(msg), "type '%s' cannot be interpolated into a string", ts);
                    const char *help = "add a to_string() -> String method to the type";
                    if (part_type->kind == IRON_TYPE_NULLABLE && part_type->nullable.inner &&
                        part_type->nullable.inner->kind == IRON_TYPE_OBJECT)
                        help = "check for null and interpolate the value, or call to_string() on it";
                    /* A list, tuple or function cannot be given a method:
                     * the to_string() advice could not be followed. */
                    else if (part_type->kind == IRON_TYPE_ARRAY)
                        help = "a list has no text form: interpolate its elements in a loop, "
                               "or join a [String] with `\", \".join(names)`";
                    else if (part_type->kind == IRON_TYPE_TUPLE)
                        help = "take the tuple apart with `val (a, b) = t` and interpolate a and b";
                    else if (part_type->kind == IRON_TYPE_FUNC)
                        help = "a function has no text form; call it to interpolate its result";
                    emit_error(ctx, IRON_ERR_NOT_STRINGABLE, n->parts[i]->span, msg, help);
                }
            }
            result = iron_type_make_primitive(IRON_TYPE_STRING);
            n->resolved_type = result;
            break;
        }

        case IRON_NODE_NULL_LIT: {
            Iron_NullLit *n = (Iron_NullLit *)node;
            result = iron_type_make_primitive(IRON_TYPE_NULL);
            n->resolved_type = result;
            break;
        }

        case IRON_NODE_IDENT: {
            Iron_Ident *id = (Iron_Ident *)node;

            /* Phase 84 MUTTIER-03 E0241: pure-tier read of a mutable
             * top-level `var`. Detected by looking up the name in
             * ctx->global_scope directly (not via tc_lookup, which walks
             * the whole chain); a mutable VARIABLE registered there is a
             * top-level `var counter: Int = 0`. Top-level `val` is not
             * mutable (resolver sets is_mutable=false for IRON_NODE_VAL_DECL)
             * so val globals pass cleanly. The check runs before narrowing /
             * type resolution so it fires on every read regardless of
             * where the type came from. */
            if (ctx->in_pure_method && id->name && ctx->global_scope) {
                Iron_Symbol *global_sym =
                    iron_scope_lookup_local(ctx->global_scope, id->name);
                if (global_sym &&
                    global_sym->sym_kind == IRON_SYM_VARIABLE &&
                    global_sym->is_mutable) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot read mutable global '%s' in pure method",
                             id->name);
                    emit_error(ctx, IRON_ERR_PURE_MUTABLE_GLOBAL,
                               id->span, msg, NULL);
                }
            }

            Iron_Symbol *target_sym = tc_lookup(ctx, id->name);
            if (target_sym && target_sym->decl_node && target_sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
                unsigned required = ((Iron_FuncDecl *)target_sym->decl_node)->target_features;
                /* The optional carryless multiply tier and v4 both include
                 * v3. Neither one guarantees the other. */
                unsigned available = ctx->target_features;
                if (available & (IRON_CPU_X86_V3 | IRON_CPU_X86_V4 | IRON_CPU_X86_V3_PCLMUL))
                    available |= IRON_CPU_X86_V2 | IRON_CPU_X86_V3;
                bool compatible = (available & required) == required;
                if (required && (node != ctx->call_callee || !compatible)) {
                    emit_error(ctx, IRON_ERR_SIMD_TARGET, node->span,
                               "target-specific function cannot be called or captured from this context",
                               "use a multiversion entry point or an equally capable target on the caller");
                }
            }
            /* A built-in function (println, len, ...) has no function
             * value: the C emitter writes its calls inline. Naming one
             * anywhere but as a callee built a closure from nothing. */
            if (id->name && node != ctx->call_callee) {
                Iron_Symbol *bs = tc_lookup(ctx, id->name);
                if (bs && bs->sym_kind == IRON_SYM_FUNCTION && !bs->decl_node &&
                    bs == id->resolved_sym) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "built-in function '%s' cannot be used as a value", id->name);
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, id->span, msg,
                               "call it, or wrap the call in a function literal");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    id->resolved_type = result;
                    break;
                }
            }

            /* A function with a `var` parameter has no function value
             * (#1541): a function type does not say which parameters are
             * `var`, so a call through the value passed a copy of the
             * argument and the callee freed the list the caller still
             * held. Naming it anywhere but as the callee is an error in
             * every mode; the type is kept so nothing follows from it. */
            Iron_Symbol *value_sym = target_sym ? target_sym : id->resolved_sym;
            if (id->name && node != ctx->call_callee && value_sym &&
                value_sym->decl_node &&
                value_sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
                Iron_FuncDecl *vfd = (Iron_FuncDecl *)value_sym->decl_node;
                const char *var_name = NULL;
                for (int vp = 0; vp < vfd->param_count && !var_name; vp++) {
                    Iron_Param *prm = (Iron_Param *)vfd->params[vp];
                    if (prm && prm->kind == IRON_NODE_PARAM && prm->is_var)
                        var_name = prm->name ? prm->name : "?";
                }
                if (var_name) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "function '%s' cannot be used as a value: its parameter '%s' is `var`",
                             id->name, var_name);
                    emit_error(ctx, IRON_ERR_VAR_PARAM_FUNC_VALUE, id->span, msg,
                               "a function value takes its arguments by value and cannot change "
                               "the caller's: call the function by name");
                }
            }

            /* 1. Check narrowing map first */
            Iron_Type *narrowed = narrowing_get(ctx, id->name);
            if (narrowed) {
                result = narrowed;
                id->resolved_type = result;
                break;
            }

            /* 2. Look up in type-checker scope chain (has params + locals) */
            Iron_Symbol *tc_sym = tc_lookup(ctx, id->name);
            if (tc_sym && tc_sym->type) {
                result = tc_sym->type;
                id->resolved_type = result;
                break;
            }

            /* 3. Fall back to resolver's resolved_sym */
            if (id->resolved_sym && id->resolved_sym->type) {
                result = id->resolved_sym->type;
                id->resolved_type = result;
                break;
            }

            /* Unresolved or untyped */
            result = iron_type_make_primitive(IRON_TYPE_ERROR);
            id->resolved_type = result;
            break;
        }

        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)node;
            reject_type_as_value(ctx, be->left);
            reject_type_as_value(ctx, be->right);
            Iron_Type *lt = check_expr(ctx, be->left);
            Iron_Type *rt = NULL;
            if ((int)be->op == (int)IRON_TOK_AND || (int)be->op == (int)IRON_TOK_OR) {
                /* The right operand of `and` runs only when the left one is
                 * true (`or`: false), so it sees what the left one proves:
                 * `x != null and x > 2` reads x as T. */
                NarrowEntry *saved = narrowing_copy(ctx);
                int kill_mark = narrowing_mark(ctx);
                narrow_for_cond(ctx, be->left, (int)be->op == (int)IRON_TOK_AND);
                rt = check_expr(ctx, be->right);
                shfree(ctx->narrowed);
                ctx->narrowed = saved;
                narrowing_reapply_kills(ctx, kill_mark);
            } else {
                rt = check_expr(ctx, be->right);
            }

            /* A numeric literal operand takes the other operand's numeric
             * type: `x + 1` with `x: Int8` is Int8 arithmetic.  An integer
             * literal that does not fit an arithmetic partner is an error. */
            bool literal_range_reported = false;
            if (lt && rt && lt->kind != IRON_TYPE_ERROR &&
                rt->kind != IRON_TYPE_ERROR && !iron_type_equals(lt, rt)) {
                if (is_int_literal_narrowing(lt, rt, be->right)) {
                    retype_int_constant(be->right, lt, 0);
                    rt = lt;
                } else if (is_int_literal_narrowing(rt, lt, be->left)) {
                    retype_int_constant(be->left, rt, 0);
                    lt = rt;
                } else if (be->op == IRON_TOK_PLUS || be->op == IRON_TOK_MINUS ||
                           be->op == IRON_TOK_STAR || be->op == IRON_TOK_SLASH ||
                           be->op == IRON_TOK_PERCENT || be->op == IRON_TOK_AMP ||
                           be->op == IRON_TOK_PIPE || be->op == IRON_TOK_CARET ||
                           be->op == IRON_TOK_EQUALS || be->op == IRON_TOK_NOT_EQUALS ||
                           be->op == IRON_TOK_LESS || be->op == IRON_TOK_GREATER ||
                           be->op == IRON_TOK_LESS_EQ || be->op == IRON_TOK_GREATER_EQ) {
                    literal_range_reported =
                        literal_range_error(ctx, lt, rt, be->right) ||
                        literal_range_error(ctx, rt, lt, be->left);
                }
            }

            int op = be->op;
            bool is_comparison = (op == IRON_TOK_EQUALS || op == IRON_TOK_NOT_EQUALS ||
                                   op == IRON_TOK_LESS   || op == IRON_TOK_GREATER   ||
                                   op == IRON_TOK_LESS_EQ || op == IRON_TOK_GREATER_EQ);
            bool is_logic = (op == IRON_TOK_AND || op == IRON_TOK_OR);
            bool is_arithmetic = (op == IRON_TOK_PLUS || op == IRON_TOK_MINUS ||
                                   op == IRON_TOK_STAR || op == IRON_TOK_SLASH ||
                                   op == IRON_TOK_PERCENT);
            bool is_bitwise = (op == IRON_TOK_SHL  || op == IRON_TOK_SHR  ||
                               op == IRON_TOK_AMP  || op == IRON_TOK_PIPE ||
                               op == IRON_TOK_CARET);

            if (lt && rt && (lt->kind == IRON_TYPE_SIMD || rt->kind == IRON_TYPE_SIMD)) {
                Iron_Type *v = lt->kind == IRON_TYPE_SIMD ? lt : rt;
                Iron_Type *other = v == lt ? rt : lt;
                Iron_Node *scalar = v == lt ? be->right : be->left;
                bool bitop = op == IRON_TOK_AMP || op == IRON_TOK_PIPE || op == IRON_TOK_CARET;
                bool arithmetic = op == IRON_TOK_PLUS || op == IRON_TOK_MINUS || op == IRON_TOK_STAR ||
                                  (op == IRON_TOK_SLASH && iron_type_is_float(v->simd.elem));
                bool allowed = bitop && (v->simd.mask || iron_type_is_integer(v->simd.elem));
                allowed |= !v->simd.mask && (arithmetic || is_comparison);
                bool shift = op == IRON_TOK_SHL || op == IRON_TOK_SHR;
                if (shift) {
                    allowed = lt == v && !v->simd.mask && iron_type_is_integer(v->simd.elem) &&
                              (iron_type_is_integer(rt) || (rt->kind == IRON_TYPE_SIMD && !rt->simd.mask &&
                               rt->simd.lanes == v->simd.lanes && iron_type_is_integer(rt->simd.elem)));
                } else if (!iron_type_equals(v, other)) {
                    if (!v->simd.mask && is_int_literal_narrowing(v->simd.elem, other, scalar))
                        retype_int_constant(scalar, v->simd.elem, 0);
                    else {
                        allowed = false;
                        literal_range_error(ctx, v->simd.elem, other, scalar);
                    }
                }
                if (!allowed) {
                    int code = op == IRON_TOK_SLASH && iron_type_is_integer(v->simd.elem)
                        ? IRON_ERR_SIMD_DIVISION : IRON_ERR_TYPE_MISMATCH;
                    emit_error(ctx, code, be->span, "invalid SIMD operands", "use vectors of the same type or splat a scalar");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                } else {
                    result = is_comparison ? iron_type_make_simd(ctx->arena, v->simd.elem, v->simd.lanes, true) : v;
                }
                be->resolved_type = result;
                break;
            }
            if (lt && rt && lt->kind != IRON_TYPE_ERROR && rt->kind != IRON_TYPE_ERROR) {
                /* Phase 20 PTR-11: pointer arithmetic in checked regime is
                 * forbidden. Fires for + - * / %% when EITHER operand is
                 * IRON_TYPE_PTR. The diagnostic hint mentions Phase 25's
                 * `*unchecked T` + `Ptr.offset` escape hatch as the
                 * forward-migration path for performance-critical pointer
                 * arithmetic code. */
                if (is_arithmetic &&
                    (lt->kind == IRON_TYPE_PTR || rt->kind == IRON_TYPE_PTR)) {
                    emit_error(ctx, IRON_ERR_PTR_NO_ARITH, be->span,
                               "no pointer arithmetic in checked regime; "
                               "use Ptr.offset on *unchecked T",
                               "checked-pointer arithmetic is deferred to "
                               "Phase 25's *unchecked T regime via Ptr.offset");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    be->resolved_type = result;
                    break;
                }
                bool lt_is_int   = (lt->kind == IRON_TYPE_INT);
                bool lt_is_float = (lt->kind == IRON_TYPE_FLOAT ||
                                    lt->kind == IRON_TYPE_FLOAT32 ||
                                    lt->kind == IRON_TYPE_FLOAT64);
                bool rt_is_int   = (rt->kind == IRON_TYPE_INT);
                bool rt_is_float = (rt->kind == IRON_TYPE_FLOAT ||
                                    rt->kind == IRON_TYPE_FLOAT32 ||
                                    rt->kind == IRON_TYPE_FLOAT64);

                /* Phase 59 01d: tuple == / != — arity + element-type check.
                 * Fails the arithmetic path below (lt != rt) but is legal
                 * for equality. Result is always Bool. */
                if (is_comparison &&
                    (op == IRON_TOK_EQUALS || op == IRON_TOK_NOT_EQUALS) &&
                    lt->kind == IRON_TYPE_TUPLE && rt->kind == IRON_TYPE_TUPLE) {
                    if (lt->tuple.elem_count != rt->tuple.elem_count) {
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span,
                                   "tuple equality requires matching arity", NULL);
                    } else {
                        int i = 0;
                        for (; i < lt->tuple.elem_count; i++) {
                            if (!iron_type_equals(lt->tuple.elem_types[i],
                                                   rt->tuple.elem_types[i])) {
                                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span,
                                           "tuple equality requires matching element types", NULL);
                                break;
                            }
                        }
                        const Iron_Type *bad =
                            i == lt->tuple.elem_count ? type_unequatable_part(lt, false, 0) : NULL;
                        if (bad) {
                            /* The emitter compares tuple elements with C `==`
                             * (iron_string_equals for a String); any other
                             * element emitted C that did not compile. (#1667) */
                            char msg[512];
                            snprintf(msg, sizeof(msg),
                                     "values of type '%s' cannot be compared with '%s': "
                                     "the element of type '%s' has no '==' in a tuple",
                                     iron_type_to_string(lt, ctx->arena),
                                     op == IRON_TOK_EQUALS ? "==" : "!=",
                                     iron_type_to_string(bad, ctx->arena));
                            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span, msg,
                                       "compare the elements after taking the tuple apart");
                        }
                    }
                    result = iron_type_make_primitive(IRON_TYPE_BOOL);
                    be->resolved_type = result;
                    break;
                }

                if ((lt_is_int && rt_is_float) || (lt_is_float && rt_is_int)) {
                    emit_error(ctx, IRON_ERR_NUMERIC_CONVERSION, be->span,
                               "cannot mix Int and Float in expression without explicit cast",
                               "Use explicit cast: Float(x)");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                } else if (is_comparison) {
                    bool is_ordered = op == IRON_TOK_LESS || op == IRON_TOK_GREATER ||
                                      op == IRON_TOK_LESS_EQ || op == IRON_TOK_GREATER_EQ;
                    /* Comparison: operands must be compatible. Allowed:
                     *   - identical types
                     *   - null literal on either side (nullable checks)
                     *   - integer-with-integer / float-with-float families
                     *     (covers the historic Int32<->Int widening allowance
                     *     and literal narrowing)
                     *   - either side assignable to the other (nullable vs
                     *     inner type, interface vs implementor, ...) */
                    /* Two different integer types (or Float and Float32)
                     * are not compared implicitly (manual 2.1: mixing widths
                     * is E0202): `u < -1` with u: UInt64 compared the bit
                     * patterns and was true for u = 0. A literal operand
                     * already took its partner's type above. */
                    bool comparable =
                        iron_type_equals(lt, rt) ||
                        lt->kind == IRON_TYPE_NULL ||
                        rt->kind == IRON_TYPE_NULL ||
                        (!(iron_type_is_integer(lt) && iron_type_is_integer(rt)) &&
                         !(iron_type_is_float(lt) && iron_type_is_float(rt)) &&
                         (types_assignable(lt, rt) || types_assignable(rt, lt)));
                    const Iron_Type *opt_side =
                        lt->kind == IRON_TYPE_NULLABLE ? lt
                        : rt->kind == IRON_TYPE_NULLABLE ? rt : NULL;
                    const Iron_Type *opt_inner = opt_side ? opt_side->nullable.inner : NULL;
                    bool ordered_operands =
                        (iron_type_is_numeric(lt) && iron_type_is_numeric(rt)) ||
                        (lt->kind == IRON_TYPE_STRING && rt->kind == IRON_TYPE_STRING);
                    if (is_ordered && !ordered_operands) {
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "ordered comparison requires numeric operands or two Strings, got '%s' and '%s'",
                                 iron_type_to_string(lt, ctx->arena),
                                 iron_type_to_string(rt, ctx->arena));
                        /* An Int? or String? against its own kind of value
                         * (`s.index_of(x) < 0`): the comparison is right once
                         * the optional is known to hold a value. */
                        const Iron_Type *other = opt_side == lt ? rt : lt;
                        bool optional_of_ordered = opt_inner && other &&
                            ((iron_type_is_numeric(opt_inner) && iron_type_is_numeric(other)) ||
                             (opt_inner->kind == IRON_TYPE_STRING && other->kind == IRON_TYPE_STRING));
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span, msg,
                                   optional_of_ordered
                                       ? "the nullable side may be null: check it first, as in `x != null and x < v`"
                                       : NULL);
                    } else if (comparable && opt_side && lt->kind != IRON_TYPE_NULL &&
                        rt->kind != IRON_TYPE_NULL && opt_inner &&
                        opt_inner->kind != IRON_TYPE_PTR && opt_inner->kind != IRON_TYPE_RC &&
                        opt_inner->kind != IRON_TYPE_WEAK_RC) {
                        /* A T? operand has no value to compare until it is
                         * checked; this used to reach the C compiler. */
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "cannot compare '%s' with '%s': the nullable side may be null",
                                 iron_type_to_string(lt, ctx->arena),
                                 iron_type_to_string(rt, ctx->arena));
                        emit_error(ctx, IRON_ERR_NULLABLE_ACCESS, be->span, msg,
                                   "check it first: `x != null and x == v`");
                    } else if (!comparable) {
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "cannot compare '%s' with '%s'",
                                 iron_type_to_string(lt, ctx->arena),
                                 iron_type_to_string(rt, ctx->arena));
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span, msg,
                                   "comparison operands must have compatible types");
                    } else if ((op == IRON_TOK_EQUALS || op == IRON_TOK_NOT_EQUALS) &&
                               lt->kind != IRON_TYPE_NULL && rt->kind != IRON_TYPE_NULL &&
                               !is_unit_variant(be->left) && !is_unit_variant(be->right) &&
                               (type_unequatable_part(lt, false, 0) ||
                                type_unequatable_part(rt, false, 0))) {
                        /* `==` compares numbers, booleans, strings, enum
                         * values, pointers and handles; anything else has no
                         * equality, and comparing it emitted C that does not
                         * compile. Both sides are tested: `S == A` with S an
                         * interface passed when only the left one was. */
                        const Iron_Type *bad = type_unequatable_part(lt, false, 0)
                                                   ? lt : rt;
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "values of type '%s' cannot be compared with '%s'",
                                 iron_type_to_string(bad, ctx->arena),
                                 op == IRON_TOK_EQUALS ? "==" : "!=");
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span, msg,
                                   bad->kind == IRON_TYPE_ARRAY || bad->kind == IRON_TYPE_VIEW
                                       ? "compare the elements"
                                   : bad->kind == IRON_TYPE_ENUM
                                       ? "an enum compares with == only when its payloads do"
                                   : bad->kind == IRON_TYPE_FUNC
                                       ? "function values have no =="
                                   : bad->kind == IRON_TYPE_INTERFACE
                                       ? "interface values have no ==: compare what their methods return"
                                   : bad->kind == IRON_TYPE_TUPLE
                                       ? "compare the elements after taking the tuple apart"
                                       : "compare their fields");
                    }
                    if ((op == IRON_TOK_EQUALS || op == IRON_TOK_NOT_EQUALS) &&
                        (lt->kind == IRON_TYPE_NULL) != (rt->kind == IRON_TYPE_NULL)) {
                        /* `v == null` where v can never be null: a map's
                         * get() returns V, not V?, and this test passed
                         * silently. A binding narrowed by an outer check is
                         * left alone. */
                        Iron_Node *side = lt->kind == IRON_TYPE_NULL ? be->right : be->left;
                        Iron_Type *st = lt->kind == IRON_TYPE_NULL ? rt : lt;
                        const char *nkey = narrowing_key(ctx, side);
                        bool narrowed = nkey && narrowing_get(ctx, nkey);
                        if (!narrowed &&
                            (iron_type_is_integer(st) || iron_type_is_float(st) ||
                             st->kind == IRON_TYPE_BOOL || st->kind == IRON_TYPE_STRING ||
                             st->kind == IRON_TYPE_ENUM || st->kind == IRON_TYPE_OBJECT ||
                             st->kind == IRON_TYPE_ARRAY ||
                             (st->kind == IRON_TYPE_PTR && !st->ptr.is_unchecked))) {
                            char msg[512];
                            snprintf(msg, sizeof(msg),
                                     "comparison with null is always %s: '%s' is never null",
                                     op == IRON_TOK_EQUALS ? "false" : "true",
                                     iron_type_to_string(st, ctx->arena));
                            emit_warning(ctx, IRON_WARN_NULL_COMPARE_NEVER, be->span, msg,
                                         "only a 'T?' value can be null");
                        }
                    }
                    result = iron_type_make_primitive(IRON_TYPE_BOOL);
                } else if (is_logic) {
                    if (lt->kind != IRON_TYPE_BOOL) {
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span,
                                   "logical operator requires Bool operands", NULL);
                    }
                    result = iron_type_make_primitive(IRON_TYPE_BOOL);
                } else if (is_arithmetic) {
                    /* Phase 96 STR-01/02: special-case `+` for strings.
                     * Three cases, all triggered by op == IRON_TOK_PLUS:
                     *
                     *   1. String + non-String (or non-String + String):
                     *      fire the narrowed E0202 directly (instead of
                     *      falling through to TYPE_MISMATCH) so the
                     *      diagnostic message tells the user `+` accepts
                     *      numeric operands or two `String` values. The
                     *      `(lt==STRING) != (rt==STRING)` guard catches
                     *      both `"foo" + 42` and `42 + "foo"`.
                     *
                     *   2. String + String: set the AST bit so hir_lower
                     *      rewrites this binop into a runtime call to
                     *      iron_string_concat. No diagnostic — typecheck
                     *      succeeds and produces a String result.
                     *
                     *   3. Anything else: keep the v3.1 behavior — type-
                     *      mismatch on lt != rt; the GENERIC E0202 message
                     *      "arithmetic operator requires numeric operands"
                     *      survives for non-numeric same-type operands
                     *      (e.g. `"a" - "b"`, `true * false`) so that `-`,
                     *      `*`, `/`, `%` continue to reject those without
                     *      advertising a String overload that does not
                     *      exist for those operators. */
                    if (op == IRON_TOK_PLUS &&
                        (lt->kind == IRON_TYPE_STRING) != (rt->kind == IRON_TYPE_STRING)) {
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span,
                                   "operator `+` requires numeric operands or two `String` values",
                                   "to put a value into text, use interpolation: \"total: {n}\"");
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else if (op == IRON_TOK_PLUS &&
                               lt->kind == IRON_TYPE_STRING &&
                               rt->kind == IRON_TYPE_STRING) {
                        be->is_string_concat = true;
                        result = lt;  /* String */
                    } else if (!iron_type_equals(lt, rt)) {
                        if (!literal_range_reported)
                            emit_type_mismatch(ctx, be->span, lt, rt);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else if (!iron_type_is_numeric(lt)) {
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, be->span,
                                   "arithmetic operator requires numeric operands", NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else {
                        result = lt;
                    }
                } else if (is_bitwise) {
                    /* `& | ^ << >>` take integer operands of any width
                     * (manual 3.2); `& | ^` need both of one type, and a
                     * shift has its left operand's type whatever the
                     * count's integer type is. */
                    bool is_shift = op == IRON_TOK_SHL || op == IRON_TOK_SHR;
                    if (!iron_type_is_integer(lt) || !iron_type_is_integer(rt)) {
                        char msg[256];
                        Iron_Type *bad_t = iron_type_is_integer(lt) ? rt : lt;
                        snprintf(msg, sizeof(msg),
                                 "bitwise operator requires integer operands, got '%s'",
                                 iron_type_to_string(bad_t, ctx->arena));
                        emit_error(ctx, IRON_ERR_BITWISE_NON_INT, be->span, msg,
                                   bad_t->kind == IRON_TYPE_BOOL
                                       ? "for Bool use and / or / not; note that `==` binds tighter "
                                         "than `& | ^`, so `a & b == c` is `a & (b == c)`: "
                                         "write `(a & b) == c`"
                                       : bad_t->kind == IRON_TYPE_FLOAT
                                           ? "convert to an integer first: Int(x)" : NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else if (!is_shift && !iron_type_equals(lt, rt)) {
                        if (!literal_range_reported)
                            emit_type_mismatch(ctx, be->span, lt, rt);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else {
                        result = lt;
                    }
                } else {
                    result = lt;
                }
            } else {
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
            }

            be->resolved_type = result;
            break;
        }

        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
            reject_type_as_value(ctx, ue->operand);
            if ((int)ue->op == IRON_TOK_MINUS && ue->operand &&
                ue->operand->kind == IRON_NODE_INT_LIT)
                ctx->int_lit_negated = true;
            if (ue->op == IRON_OP_IMPLICIT_ADDRESS) {
                result = ue->resolved_type;
                break;
            }
            if ((int)ue->op == IRON_TOK_TRY) {
                result = check_try(ctx, ue);
                ue->resolved_type = result;
                break;
            }
            Iron_Type *ot = check_expr(ctx, ue->operand);
            if (ot && ot->kind == IRON_TYPE_SIMD &&
                ((ue->op == IRON_TOK_MINUS && !ot->simd.mask) ||
                 (ue->op == IRON_TOK_TILDE && (ot->simd.mask || iron_type_is_integer(ot->simd.elem))))) {
                result = ot;
            } else if (ue->op == IRON_TOK_NOT) {
                if (ot && ot->kind != IRON_TYPE_BOOL && ot->kind != IRON_TYPE_ERROR) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ue->span,
                               "'not' operator requires Bool operand", NULL);
                }
                result = iron_type_make_primitive(IRON_TYPE_BOOL);
            } else if (ue->op == IRON_TOK_MINUS) {
                if (ot && !iron_type_is_numeric(ot) && ot->kind != IRON_TYPE_ERROR) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ue->span,
                               "unary '-' requires numeric operand", NULL);
                }
                result = ot ? ot : iron_type_make_primitive(IRON_TYPE_ERROR);
            } else if (ue->op == IRON_TOK_TILDE) {
                if (ot && !iron_type_is_integer(ot) && ot->kind != IRON_TYPE_ERROR) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "bitwise operator '~' requires an integer operand, got '%s'",
                             iron_type_to_string(ot, ctx->arena));
                    emit_error(ctx, IRON_ERR_BITWISE_NON_INT, ue->span, msg, NULL);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                } else {
                    result = ot ? ot : iron_type_make_primitive(IRON_TYPE_ERROR);
                }
            } else {
                result = ot ? ot : iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            ue->resolved_type = result;
            break;
        }

        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            Iron_Type *expd = take_expected(ctx, node);

            /* `Simd[UInt8, 16](1, ..., 16)` (#1506) builds a vector from
             * its lanes; a mask has no call form. */
            {
                Iron_Type *lt = SIMD_WRITTEN_TYPE_CANDIDATE(ce->callee)
                    ? simd_written_type(ctx, &ce->callee) : NULL;
                if (lt) {
                    Iron_Ident *lid = (Iron_Ident *)ce->callee;
                    if (lt->kind == IRON_TYPE_SIMD && !lt->simd.mask) {
                        result = check_container_construct(ctx, lid->name, NULL, 0,
                                                           ce->args, ce->arg_count, ce->span,
                                                           &ce->desugared, expd, lid->resolved_sym);
                    } else {
                        if (lt->kind == IRON_TYPE_SIMD) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "type '%s' is not constructible with call syntax", lid->name);
                            emit_error(ctx, IRON_ERR_NOT_CALLABLE, ce->span, msg, NULL);
                        }
                        for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    }
                    ce->resolved_type = result;
                    break;
                }
            }

            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT &&
                reject_task_representation(ctx, ((Iron_Ident *)ce->callee)->name, ce->span)) {
                ce->resolved_type = result = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            /* range(n) is what a for loop walks; it has no value of its own
             * yet (`val r = range(3)` was the Int 3), and keeping it to for
             * loops leaves room for it to become an iterator. A user
             * function named range is unaffected. */
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT &&
                ((Iron_Ident *)ce->callee)->name &&
                strcmp(((Iron_Ident *)ce->callee)->name, "range") == 0 &&
                node != ctx->for_iterable) {
                Iron_Symbol *rs = ((Iron_Ident *)ce->callee)->resolved_sym;
                if (!rs) rs = tc_lookup(ctx, "range");
                if (rs && !rs->decl_node && rs->sym_kind == IRON_SYM_FUNCTION) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ce->span,
                               "range(n) is used only as the iterable of a for loop",
                               "write `for i in range(n) { ... }`");
                    for (int ai = 0; ai < ce->arg_count; ai++) check_expr(ctx, ce->args[ai]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    ce->resolved_type = result;
                    break;
                }
            }

            /* Runtime-backed stdlib containers are constructed like any
             * object: `Channel[Int](4)`, `Mutex[Int](0)`, `Box(v)`,
             * `Arena(65536)`. The call is checked as the namespace method
             * call the pipeline already lowers (`Channel.new(4)`), which
             * `desugared` carries to the HIR lowering. Runs before the user
             * generics redirect: these objects are declared generic in the
             * stdlib but their instances live in the C runtime. */
            {
                Iron_Node *cb = ce->callee;
                Iron_Node **cga = NULL;
                int cgn = 0;
                if (cb && cb->kind == IRON_NODE_INDEX) {
                    Iron_IndexExpr *cix = (Iron_IndexExpr *)cb;
                    if (cix->type_args) { cga = cix->type_args; cgn = cix->type_arg_count; }
                    else { cga = &cix->index; cgn = 1; }
                    cb = cix->object;
                }
                if (cb && cb->kind == IRON_NODE_IDENT && ((Iron_Ident *)cb)->name &&
                    (strcmp(((Iron_Ident *)cb)->name, "Map") == 0 ||
                     strcmp(((Iron_Ident *)cb)->name, "Set") == 0)) {
                    result = check_hash_construct(ctx, ((Iron_Ident *)cb)->name,
                                                  cga, cgn, ce->args, ce->arg_count,
                                                  ce->span, &ce->desugared, expd);
                    ce->resolved_type = result;
                    break;
                }
                if (cb && cb->kind == IRON_NODE_IDENT && ((Iron_Ident *)cb)->name &&
                    ctor_desugar_method(((Iron_Ident *)cb)->name)) {
                    result = check_container_construct(ctx, ((Iron_Ident *)cb)->name,
                                                       cga, cgn, ce->args, ce->arg_count,
                                                       ce->span, &ce->desugared, expd, NULL);
                    ce->resolved_type = result;
                    break;
                }
            }

            /* A construction whose type arguments its arguments inferred,
             * checked again where another instance of its object is
             * expected (an argument typed before its method was known,
             * then against the parameter; a later round): the inference
             * is redone against that instance (#1279). */
            if (ce->generic_callee && expd && ce->callee &&
                ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *gid = (Iron_Ident *)ce->generic_callee;
                Iron_Symbol *gsym = gid->kind == IRON_NODE_IDENT && gid->name
                    ? iron_scope_lookup(ctx->global_scope, gid->name) : NULL;
                Iron_Type **eargs = NULL;
                int eargc = 0;
                Iron_ObjectDecl *einst = gsym && gsym->decl_node
                    ? expected_instance_of(gsym->decl_node, expd, &eargs, &eargc) : NULL;
                const char *cur = ((Iron_Ident *)ce->callee)->name;
                if (einst && cur && strcmp(cur, einst->name) != 0)
                    ce->callee = ce->generic_callee;
            }

            /* User generics: redirect to the instance (or, in the round
             * before the instance exists, type the call as unresolved). */
            {
                Iron_Node *gb = ce->callee;
                if (gb && gb->kind == IRON_NODE_INDEX) gb = ((Iron_IndexExpr *)gb)->object;
                Iron_Symbol *gs = (gb && gb->kind == IRON_NODE_IDENT && ((Iron_Ident *)gb)->name)
                    ? iron_scope_lookup(ctx->global_scope, ((Iron_Ident *)gb)->name) : NULL;
                if (gs && gs->decl_node && ctx->program &&
                    iron_generics_is_template(tc_objects(ctx), gs->decl_node) &&
                    !redirect_generic_call(ctx, ce, expd)) {
                    /* An argument that takes its type from the parameter
                     * waits for the instance: typed now, `shared [A(3)]`
                     * became an `__RcList[A]` for good, and a later round
                     * could not give it the `shared [I1]` of `f[shared
                     * [I1]]` (#1232). */
                    for (int i = 0; i < ce->arg_count; i++)
                        if (!arg_waits_for_param(ctx, ce->args[i]) &&
                            !value_takes_expected_type(ce->args[i]))
                            check_expr(ctx, ce->args[i]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    ce->resolved_type = result;
                    break;
                }
            }

            /* Phase 87-02 SELF-03: Self(args) inside a method body dispatches
             * to the enclosing type's anonymous init. Rewrite the callee ident
             * from "Self" to the concrete type name so the existing anonymous-
             * init dispatch path handles it without any new codegen path. */
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *self_check_id = (Iron_Ident *)ce->callee;
                if (self_check_id->name &&
                    strcmp(self_check_id->name, "Self") == 0) {
                    if (!ctx->enclosing_type_name) {
                        /* E0259: Self used outside method context. */
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_SELF_OUTSIDE_CONTEXT,
                                       ce->span,
                                       "'Self' is only valid in method or interface "
                                       "signature return types, not in free function "
                                       "or top-level contexts",
                                       NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        ce->resolved_type = result;
                        break;
                    }
                    /* Rewrite "Self" ident to the concrete enclosing type name
                     * so the anonymous-init dispatch below handles it normally. */
                    self_check_id->name = ctx->enclosing_type_name;
                    /* In an interface default this name stands for Self (#1594). */
                    if (ctx->in_iface_default) self_check_id->stands_for_self = true;
                }
            }

            /* Disambiguation: if callee is an Ident that resolves to a type,
             * treat this CallExpr as object construction (per plan decision). */
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *callee_id = (Iron_Ident *)ce->callee;
                Iron_Symbol *callee_sym = iron_scope_lookup(ctx->global_scope, callee_id->name);
                if (callee_sym && callee_sym->sym_kind == IRON_SYM_TYPE) {
                    /* Primitive type cast: Float(x), Int(x), Bool(x), etc.
                     * When the target type is a numeric/bool primitive and
                     * exactly one argument is provided, treat as a cast. */
                    Iron_Type *target_t = callee_sym->type;
                    if (target_t && ce->arg_count == 1) {
                        bool is_numeric_or_bool = false;
                        switch ((int)(target_t->kind)) {
                            case IRON_TYPE_INT:
                            case IRON_TYPE_INT8:
                            case IRON_TYPE_INT16:
                            case IRON_TYPE_INT32:
                            case IRON_TYPE_INT64:
                            case IRON_TYPE_UINT:
                            case IRON_TYPE_UINT8:
                            case IRON_TYPE_UINT16:
                            case IRON_TYPE_UINT32:
                            case IRON_TYPE_UINT64:
                            case IRON_TYPE_FLOAT:
                            case IRON_TYPE_FLOAT32:
                            case IRON_TYPE_FLOAT64:
                            case IRON_TYPE_BOOL:
                                is_numeric_or_bool = true;
                                break;
                            /* -Wswitch-enum opt-out: cast-target check accepts
                             * only numeric + bool targets; every other kind
                             * falls through leaving is_numeric_or_bool false
                             * so non-primitive "casts" stay as ordinary calls. */
                            default:
                                break;
                        }
                        if (is_numeric_or_bool) {
                            /* Type-check the argument */
                            Iron_Type *src_type = check_expr(ctx, ce->args[0]);

                            /* Cast source validation: source must be numeric or bool */
                            if (src_type && src_type->kind != IRON_TYPE_ERROR) {
                                bool src_ok = iron_type_is_numeric(src_type) ||
                                              src_type->kind == IRON_TYPE_BOOL;
                                if (!src_ok) {
                                    char msg[256];
                                    const char *src_s = iron_type_to_string(src_type, ctx->arena);
                                    const char *tgt_s = iron_type_to_string(target_t, ctx->arena);
                                    snprintf(msg, sizeof(msg),
                                             "cannot cast '%s' to '%s': source must be numeric or Bool",
                                             src_s, tgt_s);
                                    /* `Int("42")`: text is parsed, not cast. */
                                    const char *chelp = NULL;
                                    if (src_type->kind == IRON_TYPE_STRING)
                                        chelp = iron_type_is_float(target_t)
                                            ? "parse the text: s.to_float() gives a Result, s.to_float_or(default) a number"
                                            : iron_type_is_integer(target_t)
                                                ? "parse the text: s.to_int() gives a Result, s.to_int_or(default) a number"
                                                : NULL;
                                    emit_error(ctx, IRON_ERR_INVALID_CAST, ce->span, msg, chelp);
                                }
                                /* Int->Bool is disallowed (must use explicit comparison) */
                                else if (iron_type_is_integer(src_type) &&
                                         target_t->kind == IRON_TYPE_BOOL) {
                                    char msg[256];
                                    snprintf(msg, sizeof(msg),
                                             "cannot cast integer to Bool");
                                    emit_error(ctx, IRON_ERR_INVALID_CAST, ce->span, msg,
                                               "use 'x != 0' instead");
                                }
                                /* A float constant converted to an integer
                                 * type must fit it, like an integer constant
                                 * narrowed (manual 2.9): Int8(300.5) is E0311,
                                 * not the saturated 127 a run-time value gets. */
                                else if (iron_type_is_float(src_type) &&
                                         iron_type_is_integer(target_t) &&
                                         (fold_constant_float(ce->args[0], &(double){0}, 0))) {
                                    double fv = 0;
                                    (void)fold_constant_float(ce->args[0], &fv, 0);
                                    if (!float_fits_int_type(fv, target_t)) {
                                        char msg[256];
                                        snprintf(msg, sizeof(msg),
                                                 "the constant %.17g does not fit in %s",
                                                 fv, iron_type_to_string(target_t, ctx->arena));
                                        emit_error(ctx, IRON_ERR_CAST_OVERFLOW, ce->span,
                                                   msg, NULL);
                                    }
                                }
                                /* Narrowing check: wider integer -> narrower integer */
                                else if (iron_type_is_integer(src_type) &&
                                         iron_type_is_integer(target_t) &&
                                         type_bit_width(src_type) > type_bit_width(target_t)) {
                                    /* Check if source is a constant that fits */
                                    if (ce->args[0]->kind == IRON_NODE_INT_LIT) {
                                        Iron_IntLit *lit = (Iron_IntLit *)ce->args[0];
                                        errno = 0;
                                        int64_t val = strtoll(lit->value, NULL, 10);
                                        if (errno == ERANGE || !value_fits_type(val, target_t)) {
                                            char msg[256];
                                            snprintf(msg, sizeof(msg),
                                                     "%s does not fit in %s",
                                                     lit->value,
                                                     iron_type_to_string(target_t, ctx->arena));
                                            emit_error(ctx, IRON_ERR_CAST_OVERFLOW, ce->span,
                                                       msg, NULL);
                                        }
                                        /* else: constant fits, no warning */
                                    } else {
                                        char msg[256];
                                        const char *src_s = iron_type_to_string(src_type, ctx->arena);
                                        const char *tgt_s = iron_type_to_string(target_t, ctx->arena);
                                        snprintf(msg, sizeof(msg),
                                                 "narrowing cast from '%s' to '%s' may lose data",
                                                 src_s, tgt_s);
                                        emit_warning(ctx, IRON_WARN_NARROWING_CAST, ce->span,
                                                     msg, "verify value is in range");
                                    }
                                }
                                /* Phase 4 Plan 04-01 (EDIT-07): redundant-cast
                                 * check. `Float(x)` where x is already Float
                                 * (or any primitive cast where src kind ==
                                 * target kind) is a no-op. Emit a warning
                                 * whose .suggestion is the bare inner
                                 * expression so the code-action dispatcher
                                 * can propose "remove cast". */
                                else if (src_type->kind == target_t->kind) {
                                    const char *src_s = iron_type_to_string(src_type, ctx->arena);
                                    char msg[256];
                                    snprintf(msg, sizeof(msg),
                                             "redundant cast — expression already has type '%s'",
                                             src_s);
                                    /* Best-effort inner-expression text. For
                                     * literal Iron_IntLit / Iron_FloatLit we
                                     * have the source-string directly; fall
                                     * back to the printed type-string for
                                     * non-literal expressions. Either way
                                     * .suggestion is non-NULL. */
                                    const char *inner = NULL;
                                    Iron_Node *a = ce->args[0];
                                    if (a && a->kind == IRON_NODE_INT_LIT) {
                                        Iron_IntLit *il = (Iron_IntLit *)a;
                                        if (il->value) inner = iron_arena_strdup(
                                            ctx->arena, il->value, strlen(il->value));
                                    } else if (a && a->kind == IRON_NODE_FLOAT_LIT) {
                                        Iron_FloatLit *fl = (Iron_FloatLit *)a;
                                        if (fl->value) inner = iron_arena_strdup(
                                            ctx->arena, fl->value, strlen(fl->value));
                                    } else if (a && a->kind == IRON_NODE_IDENT) {
                                        Iron_Ident *id = (Iron_Ident *)a;
                                        if (id->name) inner = iron_arena_strdup(
                                            ctx->arena, id->name, strlen(id->name));
                                    }
                                    if (!inner) inner = iron_arena_strdup(
                                        ctx->arena, "<expr>", strlen("<expr>"));
                                    emit_warning(ctx, IRON_WARN_REDUNDANT_CAST,
                                                 ce->span, msg, inner);
                                }
                            }

                            /* Mark as primitive cast for the lowerer */
                            ce->is_primitive_cast = true;
                            result = target_t;
                            ce->resolved_type = result;
                            callee_id->resolved_type = result;
                            break;
                        }
                    }
                    /* Phase 85 INIT-14 E0251: constructing an instance of the
                     * enclosing type inside an init body is delegation; emit
                     * and fall through so arg-type errors still surface. */
                    if (ctx->in_init_method && ctx->current_method_type &&
                        callee_id->name &&
                        strcmp(callee_id->name, ctx->current_method_type) == 0) {
                        emit_error(ctx, IRON_ERR_INIT_DELEGATION, ce->span,
                                   "init cannot delegate to another init of "
                                   "the enclosing type",
                                   NULL);
                    }

                    /* Treat as construction: validate args against fields.
                     *
                     * PROT-04 rewrite (rank 5, AUDIT-01): SYM_TYPE can point to
                     * Iron_InterfaceDecl, Iron_EnumDecl, or NULL (builtin primitive
                     * types). The previous code cast decl_node to Iron_ObjectDecl
                     * unconditionally and silently misread interface/enum memory
                     * (or NULL-deref'd for builtins). Guard on decl_node->kind
                     * before the concrete cast and emit a diagnostic for the
                     * non-object case instead of proceeding with a bogus cast. */
                    if (!callee_sym->decl_node ||
                        callee_sym->decl_node->kind != IRON_NODE_OBJECT_DECL) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "type '%s' is not constructible with call syntax",
                                 callee_id->name);
                        emit_error(ctx, IRON_ERR_NOT_CALLABLE, ce->span, msg, NULL);
                        for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        ce->resolved_type = result;
                        callee_id->resolved_type = result;
                        break;
                    }
                    /* HARD-10 REPLACE (audit row typecheck.c:1435):
                     * callee_sym->decl_node can be IRON_NODE_ERROR after parse
                     * recovery — early-return with a diagnostic instead of aborting. */
                    if (!callee_sym->decl_node ||
                        callee_sym->decl_node->kind != IRON_NODE_OBJECT_DECL) {
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE,
                                       IRON_ERR_UNDEFINED_VAR, ce->span,
                                       "skipping partially-parsed object construction",
                                       NULL);
                        for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        ce->resolved_type = result;
                        callee_id->resolved_type = result;
                        break;
                    }
                    Iron_ObjectDecl *od = (Iron_ObjectDecl *)callee_sym->decl_node;
                    int field_count = od->field_count;

                    /* Phase 85 INIT-08: dispatch Type(args) to the explicit
                     * anonymous init when one exists (synth or user-written).
                     * Param shape on an init MethodDecl is [self, ...declared
                     * params] so the explicit-param count is param_count - 1.
                     * If no anonymous init is declared, fall through to the
                     * v2.2 field-shape positional check (pure-superset
                     * preservation through Phase 87). */
                    Iron_MethodDecl *anon_init = iron_find_init_by_name(
                        ctx, callee_id->name, NULL);
                    if (anon_init) {
                        char what_init[256];
                        snprintf(what_init, sizeof(what_init), "init of '%s'",
                                 callee_id->name);
                        report_private_member(ctx, anon_init->is_pub, anon_init->span,
                                              ce->span, true, what_init);
                        int init_param_count = anon_init->param_count > 0
                            ? anon_init->param_count - 1 : 0;
                        if (ce->arg_count != init_param_count) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "init '%s' expects %d argument(s), got %d",
                                     callee_id->name, init_param_count,
                                     ce->arg_count);
                            emit_error(ctx, IRON_ERR_ARG_COUNT, ce->span, msg, NULL);
                            for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                        } else {
                            for (int i = 0; i < ce->arg_count; i++) {
                                Iron_Param *pp =
                                    (Iron_Param *)anon_init->params[i + 1];
                                Iron_Type *param_t = pp
                                    ? resolve_type_annotation(ctx, pp->type_ann)
                                    : NULL;
                                /* The parameter type shapes a literal argument
                                 * (`Grid([1, 2])` for a `[Int; <=4]` field). */
                                Iron_Type *arg_t = check_parameter_value(ctx, &ce->args[i], param_t, pp);
                                check_var_param_arg(ctx, pp, ce->args[i]);
                                note_integer_argument(ce->args[i], pp, param_t);

                                if (arg_t && param_t &&
                                    arg_t->kind   != IRON_TYPE_ERROR &&
                                    param_t->kind != IRON_TYPE_ERROR &&
                                    !types_assignable(param_t, arg_t) &&
                                    !is_int_literal_narrowing(param_t, arg_t, ce->args[i]) &&
            !literal_range_error(ctx, param_t, arg_t, ce->args[i])) {
                                    char msg[256];
                                    snprintf(msg, sizeof(msg),
                                             "init param '%s' expects '%s', got '%s'",
                                             pp && pp->name ? pp->name : "?",
                                             iron_type_to_string(param_t, ctx->arena),
                                             iron_type_to_string(arg_t, ctx->arena));
                                    emit_error(ctx, IRON_ERR_ARG_TYPE,
                                               ce->args[i]->span, msg, NULL);
                                }
                                if (is_int_literal_narrowing(param_t, arg_t, ce->args[i])) {
                                    ((Iron_IntLit *)ce->args[i])->resolved_type = param_t;
                                }
                            }
                        }
                        /* Check generic constraints still apply — they are
                         * tied to the ObjectDecl, not the init. */
                        if (od->generic_param_count > 0 && od->generic_params) {
                            Iron_Type *concrete[16];
                            int gc = od->generic_param_count < 16 ? od->generic_param_count : 16;
                            for (int gi = 0; gi < gc; gi++) concrete[gi] = NULL;
                            check_generic_constraints(ctx, od->generic_params,
                                                      od->generic_param_count,
                                                      concrete, gc, ce->span);
                        }
                        result = callee_sym->type;
                        ce->resolved_type = result;
                        callee_id->resolved_type = result;
                        break;
                    }

                    report_private_field_construction(ctx, od, ce->span);
                    if (ce->arg_count != field_count) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "object '%s' has %d field(s), but %d argument(s) given",
                                 callee_id->name, field_count, ce->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, ce->span, msg, NULL);
                        for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                    } else {
                        for (int i = 0; i < ce->arg_count; i++) {
                            Iron_Field *fld = (Iron_Field *)od->fields[i];
                            Iron_Type *fld_t = resolve_type_annotation(ctx, fld->type_ann);
                            Iron_Type *arg_t = check_field_value(ctx, od->name, fld, &ce->args[i], fld_t, fld->name);
                            if (arg_t && fld_t &&
                                arg_t->kind  != IRON_TYPE_ERROR &&
                                fld_t->kind  != IRON_TYPE_ERROR &&
                                !types_assignable(fld_t, arg_t) &&
                                !is_int_literal_narrowing(fld_t, arg_t, ce->args[i]) &&
            !literal_range_error(ctx, fld_t, arg_t, ce->args[i])) {
                                char msg[256];
                                snprintf(msg, sizeof(msg),
                                         "field '%s' expects '%s', got '%s'",
                                         fld->name,
                                         iron_type_to_string(fld_t, ctx->arena),
                                         iron_type_to_string(arg_t, ctx->arena));
                                emit_error(ctx, IRON_ERR_ARG_TYPE, ce->args[i]->span,
                                           msg, NULL);
                            }
                            /* Narrow literal args to match field type */
                            if (is_int_literal_narrowing(fld_t, arg_t, ce->args[i])) {
                                ((Iron_IntLit *)ce->args[i])->resolved_type = fld_t;
                            }
                        }
                    }
                    /* Check generic constraints on call-as-construction */
                    if (od->generic_param_count > 0 && od->generic_params) {
                        Iron_Type *concrete[16];
                        int gc = od->generic_param_count < 16 ? od->generic_param_count : 16;
                        for (int gi = 0; gi < gc; gi++) {
                            concrete[gi] = NULL;
                            /* PROT-03 row 13 (AUDIT-01 M-severity): assert kind
                             * on od->generic_params[gi] before the Iron_Ident cast. */
                            if (od->generic_params[gi])
                                IRON_NODE_ASSERT_KIND(od->generic_params[gi], IRON_NODE_IDENT);
                            Iron_Ident *gp = (Iron_Ident *)od->generic_params[gi];
                            if (!gp) continue;
                            for (int fi = 0; fi < od->field_count && fi < ce->arg_count; fi++) {
                                Iron_Field *fld = (Iron_Field *)od->fields[fi];
                                if (fld && fld->type_ann && fld->type_ann->kind == IRON_NODE_TYPE_ANNOTATION) {
                                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)fld->type_ann;
                                    if (ta->name && strcmp(ta->name, gp->name) == 0) {
                                        concrete[gi] = check_expr(ctx, ce->args[fi]);
                                        break;
                                    }
                                }
                            }
                        }
                        check_generic_constraints(ctx, od->generic_params, od->generic_param_count,
                                                  concrete, gc, ce->span);
                    }
                    result = callee_sym->type;
                    ce->resolved_type = result;
                    callee_id->resolved_type = result;
                    break;
                }
            }

            ctx->call_callee = ce->callee;
            Iron_Type *callee_type = check_expr(ctx, ce->callee);
            ctx->call_callee = NULL;

            if (!callee_type || callee_type->kind == IRON_TYPE_ERROR) {
                for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                ce->resolved_type = result;
                break;
            }

            if (callee_type->kind != IRON_TYPE_FUNC) {
                emit_error(ctx, IRON_ERR_NOT_CALLABLE, ce->span,
                           "expression is not callable", NULL);
                for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                ce->resolved_type = result;
                break;
            }

            /* Phase 84 MUTTIER-03 E0240: pure method calling an I/O builtin.
             * The hardcoded allowlist covers the v3.0 I/O surface: println,
             * print, readline. Future stdlib I/O bindings (file, network)
             * would be added here; a user-level is_io annotation on extern
             * decls is a v3.1+ item (see 84-CONTEXT.md "Claude's Discretion"
             * note on I/O list expansion). The check fires once per matched
             * name; the rest of the call pipeline still runs so arg types
             * and return-type propagation stay intact. */
            if (ctx->in_pure_method && ce->callee &&
                ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *fn_id = (Iron_Ident *)ce->callee;
                static const char *const IRON_PURE_IO_BUILTINS[] = {
                    "println", "print", "readline",
                };
                if (fn_id->name) {
                    for (size_t i = 0;
                         i < sizeof(IRON_PURE_IO_BUILTINS) /
                             sizeof(IRON_PURE_IO_BUILTINS[0]);
                         i++) {
                        if (strcmp(fn_id->name, IRON_PURE_IO_BUILTINS[i]) == 0) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "cannot call I/O function '%s' in pure method",
                                     fn_id->name);
                            emit_error(ctx, IRON_ERR_PURE_IO, ce->span, msg, NULL);
                            break;
                        }
                    }
                }
            }
            /* Phase 22 READ-04: readonly method calling I/O builtin function.
             * Mirrors IRON_ERR_PURE_IO but for the readonly tier.
             * §6: readonly methods may not perform I/O (file, network, console, log).
             * Pitfall 1 guard: !in_pure_method prevents double-emit when the
             * enclosing method is pure (ctx->in_readonly_method is true for BOTH
             * pure and readonly methods — see typecheck.c:5700). */
            if (ctx->in_readonly_method && !ctx->in_pure_method &&
                ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *fn_id_ro = (Iron_Ident *)ce->callee;
                if (fn_id_ro->name) {
                    /* REUSE IRON_PURE_IO_BUILTINS declared in the pure block above. */
                    static const char *const IRON_RO_IO_BUILTINS[] = {
                        "println", "print", "readline",
                    };
                    for (size_t i = 0;
                         i < sizeof(IRON_RO_IO_BUILTINS) /
                             sizeof(IRON_RO_IO_BUILTINS[0]);
                         i++) {
                        if (strcmp(fn_id_ro->name, IRON_RO_IO_BUILTINS[i]) == 0) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "cannot call I/O function '%s' in readonly method",
                                     fn_id_ro->name);
                            emit_error(ctx, IRON_ERR_READONLY_IO, ce->span, msg,
                                       "a readonly method cannot do I/O: drop `readonly` from it, or do the I/O in the caller");
                            break;
                        }
                    }
                }
            }

            /* Special case: len(array) -> Int.
             * The len builtin is registered as len(String)->Int, but we also
             * support len([T]) -> Int.  Detect this pattern early and bypass the
             * strict argument type check. */
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT &&
                ce->arg_count == 1) {
                Iron_Ident *fn_id = (Iron_Ident *)ce->callee;
                if (strcmp(fn_id->name, "len") == 0) {
                    rc_list_unwrap_expr(ctx, &ce->args[0]);   /* len(rc [T]) */
                    Iron_Type *arg_t = check_expr(ctx, ce->args[0]);
                    if (arg_t && arg_t->kind == IRON_TYPE_ARRAY) {
                        result = iron_type_make_primitive(IRON_TYPE_INT);
                        ce->resolved_type = result;
                        break;
                    }
                }
            }

            /* Special case: fill(count, value) -> [T].
             * Registered as fill(Int, Int) -> [Int] but we infer the element
             * type from the second argument to support fill(n, 0.0) -> [Float]. */
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT &&
                ce->arg_count == 2) {
                Iron_Ident *fn_id = (Iron_Ident *)ce->callee;
                if (strcmp(fn_id->name, "fill") == 0) {
                    Iron_Type *count_t = check_expr(ctx, ce->args[0]);
                    Iron_Type *val_t   = check_expr(ctx, ce->args[1]);
                    /* Count must be Int */
                    if (count_t && count_t->kind != IRON_TYPE_INT &&
                        count_t->kind != IRON_TYPE_ERROR) {
                        emit_error(ctx, IRON_ERR_ARG_TYPE, ce->args[0]->span,
                                   "fill() first argument must be Int", NULL);
                    }
                    /* Return type is [T] where T is the type of val (not
                     * a tuple: no list holds one, #1312) */
                    if (type_is_tuple_elem(val_t)) {
                        report_tuple_list(ctx, ce->span);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else if (val_t) {
                        result = iron_type_make_array(ctx->arena, val_t, -1, false);
                    } else {
                        result = iron_type_make_array(ctx->arena,
                                   iron_type_make_primitive(IRON_TYPE_INT), -1, false);
                    }
                    ce->resolved_type = result;
                    break;
                }
            }

            /* Check arg count */
            int expected_count = callee_type->func.param_count;
            /* Phase 18 PARM-03: lookup callee FuncDecl once for per-param
             * is_var enforcement at the call site. Free-function path; the
             * IRON_NODE_METHOD_CALL handler below carries the method-call
             * sibling check (Pitfall 3 method-call coverage lock). */
            Iron_FuncDecl *fd_for_parm = NULL;
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *fn_id = (Iron_Ident *)ce->callee;
                Iron_Symbol *fn_sym =
                    fn_id->name
                        ? iron_scope_lookup(ctx->global_scope, fn_id->name)
                        : NULL;
                /* A local binding of function type with the name of a
                 * top-level function shadows it: the call goes through the
                 * binding, so the function's `var` parameters do not apply. */
                if (fn_id->resolved_sym &&
                    fn_id->resolved_sym->sym_kind != IRON_SYM_FUNCTION)
                    fn_sym = NULL;
                if (fn_sym && fn_sym->sym_kind == IRON_SYM_FUNCTION &&
                    fn_sym->decl_node &&
                    fn_sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
                    fd_for_parm = (Iron_FuncDecl *)fn_sym->decl_node;
                }
            }
            if (ctx->target_features != (fd_for_parm ? fd_for_parm->target_features : 0u)) {
                for (int i = -1; i < expected_count; i++) {
                    Iron_Type *t = i < 0 ? callee_type->func.return_type : callee_type->func.param_types[i];
                    if (t && t->kind == IRON_TYPE_SIMD && t->simd.lanes * iron_simd_lane_bits(t->simd.elem->kind) > 128)
                        emit_error(ctx, IRON_ERR_SIMD_ABI, ce->span,
                                   "wide SIMD arguments and results cannot cross a target boundary", "pass a view instead");
                }
            }


            /* Builtin assert takes an optional message: assert(cond). */
            bool assert_without_msg = false;
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT &&
                ce->arg_count == 1 && expected_count == 2) {
                Iron_Ident *as_id = (Iron_Ident *)ce->callee;
                Iron_Symbol *as_sym = as_id->name
                    ? iron_scope_lookup(ctx->global_scope, as_id->name) : NULL;
                assert_without_msg = as_sym && !as_sym->decl_node &&
                                     as_id->name && strcmp(as_id->name, "assert") == 0;
            }
            if (ce->arg_count != expected_count && !assert_without_msg) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "expected %d argument(s), got %d",
                         expected_count, ce->arg_count);
                const char *callee_name = (ce->callee && ce->callee->kind == IRON_NODE_IDENT)
                    ? ((Iron_Ident *)ce->callee)->name : "the function";
                /* The declaration's names, when it is the one the type
                 * came from: a second declaration of the name (E0201) can
                 * have fewer parameters, and reading its list up to the
                 * type's count ran past it. */
                Iron_Node **sig_params =
                    (fd_for_parm && fd_for_parm->param_count == expected_count)
                        ? fd_for_parm->params : NULL;
                emit_error(ctx, IRON_ERR_ARG_COUNT, ce->span, msg,
                           params_signature(ctx, callee_name, sig_params,
                                            expected_count, 0,
                                            callee_type->func.param_types));
                for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
            } else {
                /* Check arg types */
                for (int i = 0; i < ce->arg_count; i++) {
                    Iron_Type *param_type = callee_type->func.param_types[i];
                    Iron_Param *formal = fd_for_parm && i < fd_for_parm->param_count
                        ? (Iron_Param *)fd_for_parm->params[i] : NULL;
                    Iron_Type *arg_type = check_parameter_value(ctx, &ce->args[i], param_type, formal);
                    if (intr_coerce_view_arg(ctx, &ce->args[i], param_type))
                        arg_type = ((Iron_ExprNode *)ce->args[i])->resolved_type;
                    if (param_type && arg_type &&
                        param_type->kind != IRON_TYPE_ERROR &&
                        arg_type->kind   != IRON_TYPE_ERROR &&
                        !types_assignable(param_type, arg_type) &&
                        !is_int_literal_narrowing(param_type, arg_type, ce->args[i]) &&
            !literal_range_error(ctx, param_type, arg_type, ce->args[i])) {
                        /* Phase 25 PTR-02/03/UNCK-05 (Plan 25-01): specialize to
                         * E0289 IRON_ERR_PTR_REGIME_MISMATCH when both types are
                         * IRON_TYPE_PTR and is_unchecked differs (regime crossing
                         * at call-arg site). Specificity over generic IRON_ERR_ARG_TYPE.
                         * RESEARCH Pitfall 2: same regime-mismatch predicate fires at
                         * val/var-decl + call-arg + return (three sites). */
                        if (param_type->kind == IRON_TYPE_PTR &&
                            arg_type->kind   == IRON_TYPE_PTR &&
                            param_type->ptr.is_unchecked != arg_type->ptr.is_unchecked) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "argument %d regime mismatch: expected '%s', got '%s'; "
                                     "checked and unchecked pointer regimes are disjoint",
                                     i + 1,
                                     iron_type_to_string(param_type, ctx->arena),
                                     iron_type_to_string(arg_type, ctx->arena));
                            emit_error(ctx, IRON_ERR_PTR_REGIME_MISMATCH,
                                       ce->args[i]->span, msg,
                                       "checked (*T) and unchecked (*unchecked T) pointers do not convert into each other; get an *unchecked T from Box.unwrap()");
                        } else {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "argument %d type mismatch: expected '%s', got '%s'",
                                     i + 1,
                                     iron_type_to_string(param_type, ctx->arena),
                                     iron_type_to_string(arg_type, ctx->arena));
                            emit_error(ctx, IRON_ERR_ARG_TYPE, ce->args[i]->span, msg,
                                       conversion_hint(ctx, param_type, arg_type));
                        }
                    }
                    /* Narrow literal args to match parameter type */
                    if (is_int_literal_narrowing(param_type, arg_type, ce->args[i])) {
                        ((Iron_IntLit *)ce->args[i])->resolved_type = param_type;
                    }
                    if (fd_for_parm && fd_for_parm->is_extern && is_lvalue_expression(ce->args[i])) {
                        const Iron_Type *nc = iron_type_lent_part(param_type);
                        if (nc) {
                            const char *source = iron_ownership_expr(ce->args[i], ctx->arena);
                            const char *msg = iron_nocopy_message(ctx->arena, source, param_type == nc,
                                nc, "passing it to a foreign value parameter", "copy");
                            emit_error(ctx, IRON_ERR_COPY_OF_NOCOPY_TYPE, ce->args[i]->span, msg,
                                       "declare a pointer parameter in the foreign signature");
                        }
                    }
                    note_integer_argument(ce->args[i], formal, param_type);
                    check_var_param_arg(ctx, formal, ce->args[i]);
                }
            }

            /* Check generic constraints if callee is a generic function */
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *fn_id = (Iron_Ident *)ce->callee;
                Iron_Symbol *fn_sym = iron_scope_lookup(ctx->global_scope, fn_id->name);
                if (fn_sym && fn_sym->sym_kind == IRON_SYM_FUNCTION && fn_sym->decl_node) {
                    /* HARD-10 REPLACE (audit row typecheck.c:1607):
                     * fn_sym->decl_node can be IRON_NODE_ERROR after parse
                     * recovery — skip generic constraint check gracefully. */
                    if (fn_sym->decl_node->kind != IRON_NODE_FUNC_DECL) {
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE,
                                       IRON_ERR_UNDEFINED_VAR, ce->span,
                                       "skipping generic-constraint check on partially-parsed function",
                                       NULL);
                        goto skip_generic_constraints;
                    }
                    Iron_FuncDecl *fd = (Iron_FuncDecl *)fn_sym->decl_node;
                    if (fd->generic_param_count > 0 && fd->generic_params) {
                        Iron_Type *concrete[16];
                        int gc = fd->generic_param_count < 16 ? fd->generic_param_count : 16;
                        for (int gi = 0; gi < gc; gi++) {
                            concrete[gi] = NULL;
                            /* PROT-03 row 15 (AUDIT-01 M-severity): assert kind
                             * on fd->generic_params[gi] before the Iron_Ident cast. */
                            if (fd->generic_params[gi])
                                IRON_NODE_ASSERT_KIND(fd->generic_params[gi], IRON_NODE_IDENT);
                            Iron_Ident *gp = (Iron_Ident *)fd->generic_params[gi];
                            if (!gp) continue;
                            for (int pi = 0; pi < fd->param_count && pi < ce->arg_count; pi++) {
                                Iron_Param *fp = (Iron_Param *)fd->params[pi];
                                if (fp && fp->type_ann && fp->type_ann->kind == IRON_NODE_TYPE_ANNOTATION) {
                                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)fp->type_ann;
                                    if (ta->name && strcmp(ta->name, gp->name) == 0) {
                                        concrete[gi] = check_expr(ctx, ce->args[pi]);
                                        break;
                                    }
                                    if (ta->is_array && concrete[gi] == NULL) {
                                        Iron_Type *arg_t = check_expr(ctx, ce->args[pi]);
                                        if (arg_t && arg_t->kind == IRON_TYPE_ARRAY) {
                                            concrete[gi] = arg_t->array.elem;
                                        }
                                    }
                                }
                            }
                        }
                        check_generic_constraints(ctx, fd->generic_params, fd->generic_param_count,
                                                  concrete, gc, ce->span);
                    }
                }
            }
            skip_generic_constraints: ;

            result = callee_type->func.return_type
                     ? callee_type->func.return_type
                     : iron_type_make_primitive(IRON_TYPE_VOID);
            ce->resolved_type = result;
            break;
        }

        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            /* `Simd[UInt8, 64].load(v, 0)` (#1506): the receiver becomes
             * an identifier bound to the type, checked below. */
            {
                Iron_Type *lt = SIMD_WRITTEN_TYPE_CANDIDATE(mc->object)
                    ? simd_written_type(ctx, &mc->object) : NULL;
                if (lt && lt->kind == IRON_TYPE_ERROR) {
                    for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                    result = mc->resolved_type = lt;
                    break;
                }
            }
            /* A receiver that is a call returning nothing is reported
             * below, with the method named (E0220). */
            ctx->void_receiver = mc->object;
            /* A method on an `rc [T]` handle is a method on its list. */
            rc_list_unwrap_expr(ctx, &mc->object);

            if (mc->object && mc->method && strcmp(mc->method, "take") == 0 && mc->arg_count == 0) {
                Iron_Type *recv_t = check_expr(ctx, mc->object);
                if (is_task_handle(recv_t)) {
                    iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "take()", "consume");
                    /* Taking the handle out of a `var` parameter (or a
                     * field or element of one) empties it: the parameter
                     * is mutated and must stay `var` (W0614, #1379). A
                     * local may be a `val` that is taken from. */
                    {
                        Iron_Symbol *root = iron_walk_to_root_binding(mc->object);
                        if (root && root->sym_kind == IRON_SYM_PARAM) {
                            mark_requires_mutable(ctx, mc->object);
                            check_pure_param_write(ctx, mc->object, mc->span);
                        }
                    }
                    mc->is_task_take = true;
                    mc->resolved_type = result = recv_t;
                    break;
                }
                Iron_Type *moved = check_value_take(ctx, mc, recv_t);
                if (moved) {
                    mc->resolved_type = result = moved;
                    break;
                }
            }

            /* push / insert / set: the element argument takes the list's
             * element type as its expected type, so `grid.push([])` and
             * `shapes.push([Sq(1), Dot()])` infer [T] / [Shape] from the
             * list. (Later checks of the argument reuse this result.) */
            if (mc->method && mc->object && mc->arg_count > 0 &&
                (strcmp(mc->method, "push") == 0 || strcmp(mc->method, "insert") == 0 ||
                 strcmp(mc->method, "set") == 0)) {
                Iron_Type *lt = check_expr(ctx, mc->object);
                if (lt && lt->kind == IRON_TYPE_ARRAY && lt->array.elem)
                    check_expected(ctx, &mc->args[mc->arg_count - 1], lt->array.elem, "the element", false);
            }

            if (mc->method && strcmp(mc->method, "filter") == 0 && mc->object) {
                Iron_Type *ct = check_expr(ctx, mc->object);
                if (ct && ct->kind == IRON_TYPE_ARRAY && nocopy_element(ct->array.elem))
                    iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, false,
                                       nocopy_element(ct->array.elem),
                                       "filter()", "test the elements in place, or filter a list of shared references");
            }

            /* `x.copy()` on an object: the explicit duplicate (#174). An
             * object that declares its own copy method (Image.copy) keeps
             * it; the `copy { }` hook is not callable and runs inside. */
            if (mc->method && strcmp(mc->method, "copy") == 0 &&
                mc->arg_count == 0 && mc->object) {
                Iron_Type *ct = check_expr(ctx, mc->object);
                if (ct && ct->kind == IRON_TYPE_OBJECT && ct->object.decl &&
                    !hash_container_kind(ct) &&   /* Map/Set copy is their _clone */
                    !object_declares_method(ctx, ct->object.decl->name, "copy")) {
                    if (!iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "copy()", "copy") &&
                        ct->object.decl->is_nocopy) {
                        iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, true, ct,
                                           "copy()", "borrow the original through a pointer, or allocate it with `shared`");
                    }
                    mc->is_builtin_copy = true;
                    result = ct;
                    mc->resolved_type = result;
                    break;
                }
                /* On an interface value: the same deep copy an implicit
                 * copy makes (the `_copied` glue; an interface cannot
                 * declare a `copy` method). An interface with a nocopy
                 * implementor is move-only (#1341): E0286 (#1386). */
                if (ct && ct->kind == IRON_TYPE_INTERFACE && ct->interface.decl) {
                    if (!iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "copy()", "copy")) {
                        const Iron_Type *nc = iron_type_nocopy_part(ct);
                        if (nc)
                            iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, true,
                                               nc, "copy()", NULL);
                    }
                    mc->is_builtin_copy = true;
                    result = ct;
                    mc->resolved_type = result;
                    break;
                }
                /* On an optional of one of those (`x: Show?`, a `(Show, Int)?`
                 * or a `Holder?`): null, or a copy of what it holds, with
                 * no null check needed. The result is optional again. */
                if (ct && ct->kind == IRON_TYPE_NULLABLE && ct->nullable.inner) {
                    const Iron_Type *in = ct->nullable.inner;
                    bool plain_object = in->kind == IRON_TYPE_OBJECT && in->object.decl &&
                        !hash_container_kind(in) &&
                        !object_declares_method(ctx, in->object.decl->name, "copy");
                    if ((in->kind == IRON_TYPE_INTERFACE && in->interface.decl) ||
                        in->kind == IRON_TYPE_TUPLE || plain_object) {
                        if (!iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "copy()", "copy")) {
                            const Iron_Type *nc = iron_type_held_nocopy_part(ct);
                            if (nc)
                                iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span,
                                                   nc == in, nc, "copy()", NULL);
                        }
                        mc->is_builtin_copy = true;
                        result = ct;
                        mc->resolved_type = result;
                        break;
                    }
                }
                /* On a tuple: a copy of each part, so that a tuple binding
                 * that holds a list or an interface value can be taken
                 * apart (`val (a, b) = t.copy()`, #1376). */
                if (ct && ct->kind == IRON_TYPE_TUPLE) {
                    if (!iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "copy()", "copy")) {
                        const Iron_Type *nc = iron_type_held_nocopy_part(ct);
                        if (nc)
                            iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span, false,
                                               nc, "copy()", NULL);
                    }
                    mc->is_builtin_copy = true;
                    result = ct;
                    mc->resolved_type = result;
                    break;
                }
                /* On every other type (#1846): `copy()` gives the value,
                 * as naming it does for a type that is copied implicitly
                 * (a number, a string, a shared handle, a function value),
                 * and the copy of each part for one that is not (an enum,
                 * a fixed array or an optional holding a list or an
                 * interface value). A generic body can then ask for a copy
                 * of a parameter whatever its type argument is. A dynamic
                 * list, a map, a set and an object that declares its own
                 * `copy` keep theirs. */
                if (ct && copy_gives_the_value(ctx, ct) && !receiver_names_type(mc->object)) {
                    if (!iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "copy()", "copy")) {
                        const Iron_Type *nc = iron_type_held_nocopy_part(ct);
                        if (nc)
                            iron_report_nocopy(ctx->diags, ctx->arena, mc->object, mc->span,
                                               nc == ct, nc, "copy()", NULL);
                    }
                    mc->is_builtin_copy = true;
                    /* Only an optional list is not copied by naming it. */
                    mc->is_value_copy = !iron_type_owns_list(ct);
                    result = ct;
                    mc->resolved_type = result;
                    break;
                }
            }

            /* String.from_byte(b) is a static constructor. Called on a
             * String value it passed the receiver as an extra C argument. */
            if (mc->method && strcmp(mc->method, "from_byte") == 0 && mc->object &&
                !(mc->object->kind == IRON_NODE_IDENT &&
                  ((Iron_Ident *)mc->object)->name &&
                  strcmp(((Iron_Ident *)mc->object)->name, "String") == 0)) {
                Iron_Type *recv_t = check_expr(ctx, mc->object);
                if (recv_t && recv_t->kind == IRON_TYPE_STRING) {
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span,
                               "from_byte is not a String instance method",
                               "call it on the type: String.from_byte(b)");
                    for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
            }

            /* Phase 25 UNCK-06 (Plan 25-02): Ptr.offset + Ptr.diff compiler
             * builtins.  The Iron parser applies the Method-Call heuristic:
             * when the left-hand ident starts with an uppercase letter and the
             * right-hand field starts with lowercase, it produces
             * IRON_NODE_METHOD_CALL(object=IDENT("Ptr"), method="offset"|"diff")
             * rather than IRON_NODE_CALL with an IRON_NODE_FIELD_ACCESS callee.
             *
             * We intercept BEFORE the generic check_expr(mc->object) call so
             * that "Ptr" is never looked up in the symbol table (it isn't a
             * user-defined identifier) and no spurious E0200 is emitted.
             *
             * Option C: NO flag stored on Iron_MethodCallExpr.  hir_to_lir.c
             * re-runs the same by-name predicate to emit IRON_LIR_PTR_OFFSET /
             * IRON_LIR_PTR_DIFF without touching ast.h in Plan 25-02. */
            /* Containers are constructed, not built with a `.new` method:
             * `Channel.new(4)` is `Channel[Int](4)`, `Arena.with_capacity(n)`
             * is `Arena(n)`. Only the call synthesized from such a construct
             * may carry the internal `new` spelling. */
            if (mc->object && mc->object->kind == IRON_NODE_IDENT && mc->method &&
                !mc->is_ctor_desugar && ((Iron_Ident *)mc->object)->name &&
                (ctor_desugar_method(((Iron_Ident *)mc->object)->name) ||
                 strcmp(((Iron_Ident *)mc->object)->name, "Map") == 0 ||
                 strcmp(((Iron_Ident *)mc->object)->name, "Set") == 0) &&
                (strcmp(mc->method, "new") == 0 ||
                 strcmp(mc->method, "with_capacity") == 0 ||
                 strcmp(mc->method, "new_threadsafe") == 0)) {
                const char *tn = ((Iron_Ident *)mc->object)->name;
                char msg[256], hint[256];
                snprintf(msg, sizeof(msg), "'%s' has no method '%s'", tn, mc->method);
                if (strcmp(mc->method, "new_threadsafe") == 0)
                    snprintf(hint, sizeof(hint), "write Arena.synchronized(bytes)");
                else if (strcmp(tn, "Arena") == 0)
                    snprintf(hint, sizeof(hint), "construct it: Arena(bytes)");
                else if (strcmp(tn, "Channel") == 0)
                    snprintf(hint, sizeof(hint), "construct it: Channel[Int](capacity)");
                else if (strcmp(tn, "Box") == 0)
                    snprintf(hint, sizeof(hint), "construct it: Box(value) or Box[T](value)");
                else if (strcmp(tn, "Map") == 0)
                    snprintf(hint, sizeof(hint), "construct it: Map[String, Int]()");
                else if (strcmp(tn, "Set") == 0)
                    snprintf(hint, sizeof(hint), "construct it: Set[Int]()");
                else
                    snprintf(hint, sizeof(hint), "construct it: %s[Int](value)", tn);
                emit_error(ctx, IRON_ERR_CTOR_SPELLING, mc->span, msg, hint);
                for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                mc->resolved_type = result;
                break;
            }

            if (mc->object && mc->object->kind == IRON_NODE_IDENT && mc->method) {
                Iron_Type *it = check_intrinsic_static(ctx, mc,
                                                       ((Iron_Ident *)mc->object)->name);
                if (it) { result = it; break; }
            }

            if (mc->object && mc->object->kind == IRON_NODE_IDENT && mc->method) {
                Iron_Ident *obj_id_ptr = (Iron_Ident *)mc->object;
                bool is_ptr_ns = obj_id_ptr->name &&
                                 strcmp(obj_id_ptr->name, "Ptr") == 0;
                bool is_ptr_offset = is_ptr_ns && strcmp(mc->method, "offset") == 0;
                bool is_ptr_diff   = is_ptr_ns && strcmp(mc->method, "diff")   == 0;

                if (is_ptr_ns && (!strcmp(mc->method, "of") || !strcmp(mc->method, "cast"))) {
                    bool cast = !strcmp(mc->method, "cast");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    if (mc->arg_count != 1 || mc->generic_arg_count != (cast ? 1 : 0)) {
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span,
                                   cast ? "expected Ptr.cast[U](p)" : "expected Ptr.of(place)", NULL);
                        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                    } else {
                        Iron_Type *arg = check_expr(ctx, mc->args[0]);
                        if (cast) {
                            ctx->void_arg_ok = true;   /* Ptr.cast[Void] */
                            Iron_Type *target = resolve_type_annotation(ctx, mc->generic_args[0]);
                            ctx->void_arg_ok = false;
                            if (!arg || arg->kind != IRON_TYPE_PTR || !arg->ptr.is_unchecked)
                                emit_error(ctx, IRON_ERR_PTR_REGIME_MISMATCH, mc->span,
                                           "Ptr.cast requires an unchecked pointer", NULL);
                            else
                                result = iron_type_make_ptr(ctx->arena, target, true);
                        } else if (!addressable_place(mc->args[0]) || !arg ||
                                   arg->kind == IRON_TYPE_VOID) {
                            emit_error(ctx, IRON_ERR_PTR_ADDRESS_OF_TEMPORARY, mc->span,
                                       "Ptr.of requires an addressable place", NULL);
                        } else {
                            result = iron_type_make_ptr(ctx->arena, arg, true);
                        }
                    }
                    mc->resolved_type = result;
                    break;
                }

                if (is_ptr_offset) {
                    /* Ptr.offset(p: *unchecked T, n: Int) -> *unchecked T */
                    if (mc->arg_count != 2) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "Ptr.offset expects 2 arguments (p, n), got %d",
                                 mc->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    Iron_Type *arg0_t = check_expr(ctx, mc->args[0]);
                    Iron_Type *arg1_t = check_expr(ctx, mc->args[1]);
                    if (iron_type_is_void_pointer(arg0_t)) {
                        emit_error(ctx, IRON_ERR_OPAQUE_POINTER, mc->span,
                                   "pointer arithmetic requires a sized pointee", "cast the pointer first");
                        result = mc->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                        break;
                    }
                    if (!arg0_t || arg0_t->kind != IRON_TYPE_PTR ||
                        !arg0_t->ptr.is_unchecked) {
                        emit_error(ctx, IRON_ERR_PTR_ARITH_CHECKED,
                                   mc->args[0]->span,
                                   "Ptr.offset requires *unchecked T as first argument",
                                   "S4.3: Ptr.offset requires *unchecked T; use "
                                   "Box.unwrap() or Ptr.of(place) for explicit "
                                   "pointer arithmetic");
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (!arg1_t || arg1_t->kind != IRON_TYPE_INT) {
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->args[1]->span,
                                   "Ptr.offset second argument must be Int (element "
                                   "offset)",
                                   NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    result = arg0_t;       /* *unchecked T — same as arg0 */
                    mc->resolved_type = result;
                    break;
                }

                if (is_ptr_diff) {
                    /* Ptr.diff(p: *unchecked T, q: *unchecked T) -> Int */
                    if (mc->arg_count != 2) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "Ptr.diff expects 2 arguments (p, q), got %d",
                                 mc->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    Iron_Type *arg0_t = check_expr(ctx, mc->args[0]);
                    Iron_Type *arg1_t = check_expr(ctx, mc->args[1]);
                    if (iron_type_is_void_pointer(arg0_t) || iron_type_is_void_pointer(arg1_t)) {
                        emit_error(ctx, IRON_ERR_OPAQUE_POINTER, mc->span,
                                   "pointer arithmetic requires a sized pointee", "cast the pointer first");
                        result = mc->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                        break;
                    }
                    if (!arg0_t || arg0_t->kind != IRON_TYPE_PTR ||
                        !arg0_t->ptr.is_unchecked) {
                        emit_error(ctx, IRON_ERR_PTR_ARITH_CHECKED,
                                   mc->args[0]->span,
                                   "Ptr.diff requires *unchecked T as first argument",
                                   "S4.3: Ptr.diff requires *unchecked T; use "
                                   "Box.unwrap() or Ptr.of(place) for explicit "
                                   "pointer arithmetic");
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (!arg1_t || arg1_t->kind != IRON_TYPE_PTR ||
                        !arg1_t->ptr.is_unchecked) {
                        emit_error(ctx, IRON_ERR_PTR_ARITH_CHECKED,
                                   mc->args[1]->span,
                                   "Ptr.diff requires *unchecked T as second argument",
                                   "S4.3: Ptr.diff requires *unchecked T; use "
                                   "Box.unwrap() or Ptr.of(place) for explicit "
                                   "pointer arithmetic");
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    result = iron_type_make_primitive(IRON_TYPE_INT);
                    mc->resolved_type = result;
                    break;
                }

                /* Phase 33 OQ-02 (Plan 33-07): Box CONSTRUCTOR by-name dispatch
                 * — `Box.new(value)` and `Box.null[T]()`. Mirrors the Ptr.*
                 * builtin path above (RESEARCH Pattern 3 / deferred-items
                 * Option B): intercept BEFORE check_expr(mc->object) so the
                 * uppercase ident "Box" is never symbol-looked-up (no spurious
                 * E0200) and the result type `Box[elem]` is synthesized WITHOUT
                 * going through generic signature monomorphization (which would
                 * re-resolve box.iron's `value: T` annotation and re-fire E0202).
                 * The element type is carried on Iron_Type.object.elem. */
                bool is_box_ns = obj_id_ptr->name &&
                                 strcmp(obj_id_ptr->name, "Box") == 0;
                if (is_box_ns && strcmp(mc->method, "new") == 0) {
                    /* Box.new(value: T) -> Box[T]. The element type is the
                     * type of the single argument. */
                    if (mc->arg_count != 1) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "Box.new expects 1 argument (value), got %d",
                                 mc->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        for (int i = 0; i < mc->arg_count; i++)
                            check_expr(ctx, mc->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    Iron_Type *elem_t = check_expr(ctx, mc->args[0]);
                    if (!elem_t || elem_t->kind == IRON_TYPE_ERROR) {
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    Iron_Symbol *box_sym =
                        iron_scope_lookup(ctx->global_scope, "Box");
                    Iron_Type *box_t = (box_sym && box_sym->type &&
                                        box_sym->type->kind == IRON_TYPE_OBJECT)
                        ? iron_type_make_object(ctx->arena,
                                                box_sym->type->object.decl)
                        : iron_type_make_object(ctx->arena, NULL);
                    if (!box_t) box_t = iron_type_make_primitive(IRON_TYPE_ERROR);
                    if (box_t->kind == IRON_TYPE_OBJECT) box_t->object.elem = elem_t;
                    result = box_t;
                    mc->resolved_type = result;
                    break;
                }
                if (is_box_ns && strcmp(mc->method, "null") == 0) {
                    /* Box.null() -> Box[T]. The bare receiver-method shape
                     * carries no call-site element type, so the Box is left
                     * elem-less; the binding-site annotation (e.g.
                     * `val b: Box[Sample] = Box.null()`) is the channel that
                     * supplies the concrete element. With no annotation the
                     * elem stays NULL and unwrap() would surface an error. */
                    if (mc->arg_count != 0) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "Box.null takes no arguments, got %d",
                                 mc->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        for (int i = 0; i < mc->arg_count; i++)
                            check_expr(ctx, mc->args[i]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    Iron_Symbol *box_sym =
                        iron_scope_lookup(ctx->global_scope, "Box");
                    Iron_Type *box_t = (box_sym && box_sym->type &&
                                        box_sym->type->kind == IRON_TYPE_OBJECT)
                        ? iron_type_make_object(ctx->arena,
                                                box_sym->type->object.decl)
                        : iron_type_make_object(ctx->arena, NULL);
                    if (!box_t) box_t = iron_type_make_primitive(IRON_TYPE_ERROR);
                    /* In a typed position (a return, a tuple component, an
                     * argument) the element comes from the expected type:
                     * an elem-less Box was emitted as an undeclared
                     * Iron_Box. */
                    Iron_Type *box_expd = expected_container(take_expected(ctx, node), "Box");
                    if (box_expd && box_t->kind == IRON_TYPE_OBJECT)
                        box_t->object.elem = box_expd->object.elem;
                    result = box_t;
                    mc->resolved_type = result;
                    break;
                }

                /* Phase 33 STDLIB-07/08/09 (Plan 33-05): nocopy resource-type
                 * CONSTRUCTOR by-name dispatch — Mutex.new / RWLock.new /
                 * Channel.new / FileHandle.open. Mirrors the Box constructor
                 * dispatch above (RESEARCH Pattern 3 / Box[T] precedent): the
                 * uppercase namespace ident is never symbol-looked-up, the
                 * arguments are still type-checked, and the result is the
                 * synthesized nocopy object type (with object.elem set for the
                 * generic ones so the receiver-form methods + emit synthesis
                 * can recover the element type). Because the result object's
                 * decl->is_nocopy is true, `var b = a` then trips E0286 at the
                 * VAL_DECL nocopy-copy guard below. */
                {
                    struct { const char *ns; const char *method; bool generic; }
                        ctors[] = {
                            { "Mutex",      "new",  true  },
                            { "RWLock",     "new",  true  },
                            { "Channel",    "new",  true  },
                            { "FileHandle", "_adopt", false },
                        };
                    for (size_t ci = 0;
                         ci < sizeof(ctors) / sizeof(ctors[0]); ci++) {
                        if (!obj_id_ptr->name ||
                            strcmp(obj_id_ptr->name, ctors[ci].ns) != 0 ||
                            strcmp(mc->method, ctors[ci].method) != 0)
                            continue;
                        /* Type-check the argument(s) (value/capacity/path). The
                         * element type is the first arg for the generic ctors. */
                        Iron_Type *arg0_t = NULL;
                        for (int ai = 0; ai < mc->arg_count; ai++) {
                            Iron_Type *t = check_expr(ctx, mc->args[ai]);
                            if (ai == 0) arg0_t = t;
                        }
                        Iron_Symbol *sym =
                            iron_scope_lookup(ctx->global_scope, ctors[ci].ns);
                        Iron_Type *obj_t = (sym && sym->type &&
                                            sym->type->kind == IRON_TYPE_OBJECT)
                            ? iron_type_make_object(ctx->arena,
                                                    sym->type->object.decl)
                            : iron_type_make_object(ctx->arena, NULL);
                        if (!obj_t)
                            obj_t = iron_type_make_primitive(IRON_TYPE_ERROR);
                        if (obj_t->kind == IRON_TYPE_OBJECT &&
                            ctors[ci].generic && arg0_t &&
                            arg0_t->kind != IRON_TYPE_ERROR) {
                            /* For Channel.new(capacity), the element type is NOT
                             * the capacity arg — leave elem NULL there and let
                             * the binding annotation supply it (like Box.null).
                             * For Mutex/RWLock.new(value), arg0 IS the element. */
                            if (strcmp(ctors[ci].ns, "Channel") != 0)
                                obj_t->object.elem = arg0_t;
                        }
                        result = obj_t;
                        mc->resolved_type = result;
                        break;
                    }
                    if (result) break;
                }
            }

            /* `Self.f(args)` in a method or interface default body: the
             * receiver names the enclosing type. Rewritten before the
             * receiver is checked: `Self` has no symbol, so checking it first
             * typed the call Error with no diagnostic and lowering emitted a
             * call on an undeclared `Self` (#455). */
            if (mc->object && mc->object->kind == IRON_NODE_IDENT &&
                ctx->enclosing_type_name &&
                ((Iron_Ident *)mc->object)->name &&
                strcmp(((Iron_Ident *)mc->object)->name, "Self") == 0) {
                Iron_Ident *self_recv0 = (Iron_Ident *)mc->object;
                Iron_Symbol *concrete0 =
                    iron_scope_lookup(ctx->global_scope, ctx->enclosing_type_name);
                if (concrete0 && concrete0->sym_kind == IRON_SYM_TYPE) {
                    self_recv0->name = ctx->enclosing_type_name;
                    /* In an interface default this name stands for Self (#1594). */
                    if (ctx->in_iface_default) self_recv0->stands_for_self = true;
                    self_recv0->resolved_sym = concrete0;
                    self_recv0->resolved_type = concrete0->type;
                }
            }
            {
                Iron_Type *mw = check_generated_fields_call(ctx, mc);
                if (mw) {
                    result = mw;
                    mc->resolved_type = result;
                    break;
                }
            }
            ctx->void_receiver = mc->object;
            Iron_Type *obj_type_mc = check_expr(ctx, mc->object);
            /* A method of the prelude's Result is a call of the function
             * that stands behind it. (Decided on the one check of the
             * receiver: checking it a second time doubled the cost of
             * every method call, once per level of a chain.) */
            if (mc->object && mc->method && mc->generic_arg_count == 0) {
                Iron_Type *rt = obj_type_mc;
                if (is_prelude_result(rt) && !receiver_names_type(mc->object)) {
                    if (!rewrite_result_method(ctx, node, rt)) {
                        for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                        result = mc->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                        break;
                    }
                    return check_expr_impl(ctx, node);
                }
                /* A shared Result has no methods, and a shared enum cannot
                 * be matched either: say so, where the call was otherwise
                 * typed as returning nothing. */
                if (rt && rt->kind == IRON_TYPE_RC && is_prelude_result(rt->rc.inner)) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "no method '%s' on a shared Result", mc->method);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               "a shared enum can be neither asked nor matched: keep the Result in a "
                               "binding, `match` on it, and share what the `Ok` arm produces");
                    for (int i = 0; i < mc->arg_count; i++) check_expr(ctx, mc->args[i]);
                    result = mc->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                    break;
                }
            }
            if (obj_type_mc && obj_type_mc->kind != IRON_TYPE_ERROR &&
                obj_type_mc->kind != IRON_TYPE_VOID) {
                Iron_Type *it = check_intrinsic_method(ctx, mc, obj_type_mc);
                if (it) { result = it; break; }
            }
            /* A list literal argument waits for the parameter type
             * (`m.get_or(k, [])` against V, `",".join([])` against
             * [String], `o.f([1, 2])` against [Int?]): checked here first,
             * an empty one failed E0229 with no type to infer from and the
             * others kept the type of their elements. check_expr checks
             * any that no path typed. */
            for (int i = 0; i < mc->arg_count; i++) {
                if (is_plain_list_literal(mc->args[i])) continue;
                /* `b.add(Set())` likewise waits for the parameter type, and
                 * so do `shared [..]` and `weak null` (`m.put(k, shared
                 * [[]])`, #1209). */
                if (arg_waits_for_param(ctx, mc->args[i]) ||
                    value_takes_expected_type(mc->args[i])) continue;
                check_expr(ctx, mc->args[i]);
            }

            /* The receiver already failed to type-check: propagate the
             * error instead of typing the call Void (which cascaded into
             * spurious mismatches). */
            /* `println("a").println("b")`: a call that produces no value
             * has no methods; the call was typed Void and the C named an
             * undeclared Iron_unknown_<method>. */
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_VOID) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "no method '%s': the expression before '.' produces no value",
                         mc->method ? mc->method : "?");
                bool next_line = mc->object && mc->span.end_line > mc->object->span.end_line;
                emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                           next_line
                               ? "a '.' at the start of a line continues the previous line; "
                                 "remove it, or call the method on a value"
                               : "the call before '.' returns nothing (Void); call the method "
                                 "on a value");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                mc->resolved_type = result;
                break;
            }
            if ((mc->object && mc->object->kind == IRON_NODE_ERROR) ||
                (obj_type_mc && obj_type_mc->kind == IRON_TYPE_ERROR)) {
                check_readonly_io_call(ctx, mc);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                mc->resolved_type = result;
                break;
            }

            /* A method call on an un-narrowed T? is rejected like a field
             * access (it used to call an undeclared C function). */
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_NULLABLE) {
                emit_error(ctx, IRON_ERR_NULLABLE_ACCESS, mc->span,
                           "cannot call a method on a nullable value without a null check",
                           "check for null first: `if x != null { x.method() }`");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                mc->resolved_type = result;
                break;
            }

            /* Resolve handle conversions before looking up object methods. */
            if (mc->method && obj_type_mc) {
                if (strcmp(mc->method, "weak") == 0) {
                    if (obj_type_mc->kind != IRON_TYPE_RC) {
                        emit_error(ctx, IRON_ERR_WEAK_RC_DOWNGRADE_NOT_RC,
                                   mc->span,
                                   "`.weak()` is only available on shared T",
                                   "to obtain a weak reference, the receiver"
                                   " must be a shared T value; got a"
                                   " non-shared receiver");
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (mc->arg_count != 0) {
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span,
                                   "`.weak()` takes no arguments", NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    result = iron_type_make_weak_rc(ctx->arena,
                                                     obj_type_mc->rc.inner);
                    if (!result) result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(mc->method, "shared") == 0) {
                    if (obj_type_mc->kind != IRON_TYPE_WEAK_RC) {
                        emit_error(ctx, IRON_ERR_WEAK_RC_DEREF, mc->span,
                                   "`.shared()` is only available on weak T",
                                   "to obtain a strong reference from a"
                                   " weak, the receiver must be a weak"
                                   " T value");
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (mc->arg_count != 0) {
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span,
                                   "`.shared()` takes no arguments", NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    Iron_Type *strong = iron_type_make_rc(ctx->arena,
                                                          obj_type_mc->weak_rc.inner);
                    if (!strong) {
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    result = iron_type_make_nullable(ctx->arena, strong);
                    if (!result) result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
            }

            /* Phase 27 POL-08 (Plan 27-02): direct method call on a weak rc
             * receiver (any method other than .upgrade()) emits E0299. This
             * catches `w.field` indirected through a method call shape and
             * `w.user_method()` patterns that would otherwise fall through
             * to the auto-deref/method-table lookup below. */
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_WEAK_RC) {
                emit_error(ctx, IRON_ERR_WEAK_RC_DEREF, mc->span,
                           "cannot dereference `weak T` directly"
                           " (method call on weak)",
                           "use `.shared()` to obtain a strong reference;"
                           " check for null before dereferencing");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                mc->resolved_type = result;
                break;
            }

            /* Phase 20 PTR-06 (Plan 20-02a): auto-deref the receiver when
             * its resolved type is `*T`. Set is_auto_deref on the
             * Iron_MethodCallExpr so HIR lowering (Plan 20-02b) emits a
             * `iron_check_pointer_gen` + load before dispatching the method
             * against the pointee type. Single-level only per CONTEXT.md
             * lock; multi-level **T receivers fall through to existing
             * not-found / not-callable diagnostics downstream. */
            if (reject_opaque_access(ctx, obj_type_mc, mc->span)) {
                result = mc->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_PTR &&
                obj_type_mc->ptr.pointee &&
                obj_type_mc->ptr.pointee->kind != IRON_TYPE_PTR) {
                /* The methods of a list, a fixed array, a Map and a Set work
                 * on the collection in place and are not lowered through a
                 * pointer: such a call typed as Void, emitted C that did not
                 * compile, or ran without the pointer check. */
                Iron_Type *pte = obj_type_mc->ptr.pointee;
                const char *coll = NULL;
                if (pte->kind == IRON_TYPE_ARRAY) {
                    coll = (pte->array.size < 0 && !pte->array.is_bounded) ? "list" : "array";
                } else if (pte->kind == IRON_TYPE_OBJECT && pte->object.decl &&
                           pte->object.decl->name &&
                           (strcmp(pte->object.decl->name, "Map") == 0 ||
                            strcmp(pte->object.decl->name, "Set") == 0)) {
                    coll = pte->object.decl->name;
                }
                if (coll) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "method '%s' of a %s cannot be called through a pointer",
                             mc->method ? mc->method : "?", coll);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               "reach the collection through a field of the value the pointer "
                               "refers to (`p.items.len()`), or pass it to a `var` parameter");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                obj_type_mc = obj_type_mc->ptr.pointee;
                mc->is_auto_deref = true;
            }

            /* Phase 33 OQ-02 (Plan 33-07): Box RECEIVER-form by-name dispatch
             * — `boxed.unwrap()` / `boxed.is_null()` / `boxed.free()`. The
             * receiver `boxed` resolves to the builtin `Box` object type whose
             * element was stashed on object.elem by Box.new/Box.null above.
             * Placed AFTER auto-deref so a `*Box[T]` receiver folds to the Box
             * object, and BEFORE the user-method-table lookup so the builtin
             * dispatch wins (box.iron's Box.* stubs are never lowered — see
             * hir_lower.c skip + emit_ensure_box synthesis). Result types:
             *   unwrap  -> *unchecked elem   (bare T*, escapes the Box)
             *   is_null -> Bool
             *   free    -> Void              (drops the heap allocation) */
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_OBJECT &&
                obj_type_mc->object.decl &&
                obj_type_mc->object.decl->name &&
                strcmp(obj_type_mc->object.decl->name, "Box") == 0 &&
                mc->method) {
                bool box_unwrap  = strcmp(mc->method, "unwrap")  == 0;
                bool box_is_null = strcmp(mc->method, "is_null") == 0;
                bool box_free    = strcmp(mc->method, "free")    == 0;
                if (box_free) iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "free()", "consume");
                if (box_unwrap || box_is_null || box_free) {
                    if (mc->arg_count != 0) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "Box.%s takes no arguments, got %d",
                                 mc->method, mc->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (box_unwrap) {
                        Iron_Type *elem_t = obj_type_mc->object.elem;
                        if (!elem_t) {
                            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span,
                                       "cannot infer Box element type for "
                                       "unwrap(); annotate the Box binding "
                                       "(e.g. `val b: Box[T] = ...`)",
                                       NULL);
                            result = iron_type_make_primitive(IRON_TYPE_ERROR);
                            mc->resolved_type = result;
                            break;
                        }
                        /* Box.unwrap() -> *unchecked elem (bare T*, 8B).
                         * The box owns the payload, so the pointer is
                         * mutable (hot loops update in place); it also
                         * binds to a read-only *unchecked T. */
                        Iron_Type *out = iron_type_make_ptr(ctx->arena, elem_t,
                                                            true);
                        result = out ? out
                            : iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (box_is_null) {
                        result = iron_type_make_primitive(IRON_TYPE_BOOL);
                        mc->resolved_type = result;
                        break;
                    }
                    /* box_free */
                    result = iron_type_make_primitive(IRON_TYPE_VOID);
                    mc->resolved_type = result;
                    break;
                }
            }

            /* Phase 33 STDLIB-07/08/09 (Plan 33-05): nocopy resource-type
             * RECEIVER-form by-name dispatch. Mirrors the Box receiver block
             * above: runs AFTER auto-deref + BEFORE the user-method-table
             * lookup so the by-name builtin dispatch wins (the surface stubs
             * are never lowered). The receiver's object decl name selects the
             * family; object.elem carries the element type (set by the ctor
             * for Mutex, by the annotation for Channel, and propagated to the
             * guard here). Result types:
             *   m.lock()      -> MutexGuard[T]   (elem propagated from m)
             *   guard.get()   -> T
             *   guard.set(v)  -> Void
             *   ch.send(v)    -> Void
             *   ch.recv()     -> T
             *   fh.close()    -> Void */
            /* `rc Map[K, V]` / `rc Set[T]` (#193): the shared table's methods
             * are the table's; a mutator through an rc handle is allowed
             * from any binding, like other rc payloads. */
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_RC && obj_type_mc->rc.inner &&
                hash_container_kind(obj_type_mc->rc.inner) && obj_type_mc->rc.inner->object.elem &&
                mc->method) {
                Iron_Type *inner = obj_type_mc->rc.inner;
                char rhk = hash_container_kind(inner);
                Iron_Type *ht = check_hash_method(ctx, mc, inner, rhk);
                if (!ht) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "'%s' has no method '%s'",
                             iron_type_to_string(inner, ctx->arena), mc->method);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg, NULL);
                    ht = iron_type_make_primitive(IRON_TYPE_ERROR);
                }
                result = ht;
                mc->resolved_type = result;
                break;
            }

            /* A channel or lock behind a `shared` handle (#1400): its
             * methods are the channel's or the lock's, typed with its
             * element, not the stubs' unsubstituted `T`. */
            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_RC &&
                shared_resource_inner(obj_type_mc) && mc->method)
                obj_type_mc = obj_type_mc->rc.inner;

            if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_OBJECT &&
                obj_type_mc->object.decl &&
                obj_type_mc->object.decl->name &&
                mc->method) {
                const char *rn = obj_type_mc->object.decl->name;
                Iron_Type *elem = obj_type_mc->object.elem;

                char hk = hash_container_kind(obj_type_mc);
                if (hk && elem) {
                    Iron_Type *ht = check_hash_method(ctx, mc, obj_type_mc, hk);
                    if (ht) {
                        result = ht;
                        mc->resolved_type = result;
                        break;
                    }
                    char msg[256];
                    snprintf(msg, sizeof(msg), "'%s' has no method '%s'",
                             iron_type_to_string(obj_type_mc, ctx->arena), mc->method);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               hk == 'M' ? "Map methods: put, get, get_or, has, remove, len, clear, keys, values, copy, take"
                                         : "Set methods: add, has, remove, len, clear, values, copy, take");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }

                /* The resource methods typed below never looked at their
                 * arguments: `g.get([1, 2])` and `ch.send()` passed the
                 * checker and failed in the C compiler. */
                {
                    /* argument count; -1: not one of these. The value
                     * argument of set and send is checked, count and type,
                     * by check_resource_value_arg below (#1213). */
                    int want = -1;
                    const char *mm = mc->method;
                    if ((strcmp(rn, "Mutex") == 0 && strcmp(mm, "lock") == 0) ||
                        (strcmp(rn, "RWLock") == 0 &&
                         (strcmp(mm, "read") == 0 || strcmp(mm, "write") == 0)) ||
                        ((strcmp(rn, "MutexGuard") == 0 || strcmp(rn, "RWReadGuard") == 0 ||
                          strcmp(rn, "RWWriteGuard") == 0) && strcmp(mm, "get") == 0) ||
                        (strcmp(rn, "Channel") == 0 && strcmp(mm, "recv") == 0) ||
                        (strcmp(rn, "FileHandle") == 0 && strcmp(mm, "close") == 0))
                        want = 0;
                    else if (((strcmp(rn, "MutexGuard") == 0 || strcmp(rn, "RWWriteGuard") == 0) &&
                              strcmp(mm, "set") == 0) ||
                             (strcmp(rn, "Channel") == 0 && strcmp(mm, "send") == 0))
                        want = 1;
                    /* Any other method name on these types has no runtime
                     * function: `ch.close()` called an undeclared
                     * Iron_channel_close in the C. */
                    const char *known = NULL;
                    if (strcmp(rn, "Mutex") == 0) known = "lock";
                    else if (strcmp(rn, "RWLock") == 0) known = "read, write";
                    else if (strcmp(rn, "MutexGuard") == 0 ||
                             strcmp(rn, "RWWriteGuard") == 0) known = "get, set";
                    else if (strcmp(rn, "RWReadGuard") == 0) known = "get";
                    else if (strcmp(rn, "Channel") == 0) known = "send, recv";
                    if (known && want < 0) {
                        char msg[256], help[128];
                        snprintf(msg, sizeof(msg), "no method '%s' on type '%s'", mm, rn);
                        snprintf(help, sizeof(help), "%s methods: %s", rn, known);
                        const char *hc = iron_arena_strdup(ctx->arena, help, strlen(help));
                        emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg, hc);
                        for (int ai = 0; ai < mc->arg_count; ai++)
                            check_expr(ctx, mc->args[ai]);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    if (want == 0 && mc->arg_count != 0) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "'%s.%s' expects 0 argument(s), got %d",
                                 rn, mm, mc->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                    }
                }
                if (strcmp(rn, "Mutex") == 0 &&
                    strcmp(mc->method, "lock") == 0) {
                    /* m.lock() -> MutexGuard[elem]. Build a fresh MutexGuard
                     * object type carrying the same element as the Mutex. */
                    Iron_Symbol *gsym =
                        iron_scope_lookup(ctx->global_scope, "MutexGuard");
                    Iron_Type *gt = (gsym && gsym->type &&
                                     gsym->type->kind == IRON_TYPE_OBJECT)
                        ? iron_type_make_object(ctx->arena,
                                                gsym->type->object.decl)
                        : iron_type_make_object(ctx->arena, NULL);
                    if (!gt) gt = iron_type_make_primitive(IRON_TYPE_ERROR);
                    if (gt->kind == IRON_TYPE_OBJECT) gt->object.elem = elem;
                    result = gt;
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(rn, "MutexGuard") == 0 &&
                    strcmp(mc->method, "get") == 0) {
                    check_guard_get_nocopy(ctx, mc, "MutexGuard", elem);
                    result = elem ? elem
                        : iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(rn, "MutexGuard") == 0 &&
                    strcmp(mc->method, "set") == 0) {
                    check_resource_value_arg(ctx, mc, rn, elem);
                    result = iron_type_make_primitive(IRON_TYPE_VOID);
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(rn, "Channel") == 0 &&
                    strcmp(mc->method, "send") == 0) {
                    check_resource_value_arg(ctx, mc, rn, elem);
                    result = iron_type_make_primitive(IRON_TYPE_VOID);
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(rn, "Channel") == 0 &&
                    strcmp(mc->method, "recv") == 0) {
                    result = elem ? elem
                        : iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(rn, "FileHandle") == 0 &&
                    strcmp(mc->method, "close") == 0) {
                    iron_report_lent_use(ctx->arena, ctx->diags, mc->object, "close()", "consume");
                    result = iron_type_make_primitive(IRON_TYPE_VOID);
                    mc->resolved_type = result;
                    break;
                }
                /* RWLock family: l.read() -> RWReadGuard[T],
                 * l.write() -> RWWriteGuard[T], guard.get() -> T,
                 * write_guard.set(v) -> Void. Guards carry elem from the lock. */
                if (strcmp(rn, "RWLock") == 0 &&
                    (strcmp(mc->method, "read") == 0 ||
                     strcmp(mc->method, "write") == 0)) {
                    const char *gname = strcmp(mc->method, "read") == 0
                        ? "RWReadGuard" : "RWWriteGuard";
                    Iron_Symbol *gsym =
                        iron_scope_lookup(ctx->global_scope, gname);
                    Iron_Type *gt = (gsym && gsym->type &&
                                     gsym->type->kind == IRON_TYPE_OBJECT)
                        ? iron_type_make_object(ctx->arena,
                                                gsym->type->object.decl)
                        : iron_type_make_object(ctx->arena, NULL);
                    if (!gt) gt = iron_type_make_primitive(IRON_TYPE_ERROR);
                    if (gt->kind == IRON_TYPE_OBJECT) gt->object.elem = elem;
                    result = gt;
                    mc->resolved_type = result;
                    break;
                }
                if ((strcmp(rn, "RWReadGuard") == 0 ||
                     strcmp(rn, "RWWriteGuard") == 0) &&
                    strcmp(mc->method, "get") == 0) {
                    check_guard_get_nocopy(ctx, mc, rn, elem);
                    result = elem ? elem
                        : iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                if (strcmp(rn, "RWWriteGuard") == 0 &&
                    strcmp(mc->method, "set") == 0) {
                    check_resource_value_arg(ctx, mc, rn, elem);
                    result = iron_type_make_primitive(IRON_TYPE_VOID);
                    mc->resolved_type = result;
                    break;
                }
            }

            /* Phase 85 INIT-09 E0249 + INIT-14 E0251: inside an init body,
             *   (a) calling self.<anything> while any field is still
             *       unassigned emits E0249 (method call on partial self);
             *   (b) calling self.init(...) OR self.<named_init>() where
             *       <named_init> matches an is_init=true MethodDecl on the
             *       enclosing type emits E0251 (init delegation);
             *   (c) calling Type.<named_init>() where Type is the enclosing
             *       object type and <named_init> is a named init on that
             *       type also emits E0251 (explicit named-init delegation).
             * Both fire regardless of whether the callee is later found in
             * the auto-static / instance dispatch code below. */
            if (ctx->in_init_method && mc->object &&
                mc->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *obj_id_init = (Iron_Ident *)mc->object;
                bool object_is_self = obj_id_init->name &&
                                      strcmp(obj_id_init->name, "self") == 0;
                if (object_is_self) {
                    /* E0249: any self.<method>() while unassigned set non-empty. */
                    if (ctx->unassigned_fields &&
                        shlen(ctx->unassigned_fields) > 0) {
                        const char *first = ctx->unassigned_fields[0].key;
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "method call on partially-constructed self "
                                 "(field '%s' still unassigned)",
                                 first ? first : "?");
                        emit_error(ctx, IRON_ERR_INIT_METHOD_ON_PARTIAL,
                                   mc->span, msg, NULL);
                    }
                    /* E0251: delegation via self.init(...) or self.<named>. */
                    if (mc->method) {
                        bool is_anon_delegation = strcmp(mc->method, "init") == 0;
                        bool is_named_delegation =
                            !is_anon_delegation && ctx->current_method_type &&
                            iron_find_init_by_name(ctx,
                                                   ctx->current_method_type,
                                                   mc->method) != NULL;
                        if (is_anon_delegation || is_named_delegation) {
                            emit_error(ctx, IRON_ERR_INIT_DELEGATION,
                                       mc->span,
                                       "init cannot delegate to another init",
                                       NULL);
                        }
                    }
                } else {
                    /* E0251 case (c): Type.<named_init>() where the IDENT
                     * resolves to SYM_TYPE matching the enclosing current
                     * type AND <named_init> is an is_init=true MethodDecl
                     * on that type. */
                    Iron_Symbol *obj_sym_init = NULL;
                    if (obj_id_init->resolved_sym) {
                        obj_sym_init = obj_id_init->resolved_sym;
                    } else if (obj_id_init->name) {
                        obj_sym_init = iron_scope_lookup(
                            ctx->current_scope, obj_id_init->name);
                    }
                    if (obj_sym_init &&
                        obj_sym_init->sym_kind == IRON_SYM_TYPE &&
                        ctx->current_method_type && obj_id_init->name &&
                        strcmp(obj_id_init->name, ctx->current_method_type) == 0 &&
                        mc->method &&
                        iron_find_init_by_name(ctx, obj_id_init->name,
                                               mc->method) != NULL) {
                        emit_error(ctx, IRON_ERR_INIT_DELEGATION, mc->span,
                                   "init cannot delegate to another init of "
                                   "the enclosing type",
                                   NULL);
                    }
                }
            }

            /* Phase 87-02 SELF-03: Self.name(args) inside a method body
             * dispatches to the enclosing type's named init. Rewrite the
             * receiver ident from "Self" to the concrete enclosing type name
             * so the existing named-init dispatch below handles it. If outside
             * a method context, emit E0259. */
            if (mc->object && mc->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *self_recv = (Iron_Ident *)mc->object;
                if (self_recv->name && strcmp(self_recv->name, "Self") == 0) {
                    if (!ctx->enclosing_type_name) {
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_SELF_OUTSIDE_CONTEXT,
                                       mc->span,
                                       "'Self' is only valid in method or interface "
                                       "signature return types, not in free function "
                                       "or top-level contexts",
                                       NULL);
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        mc->resolved_type = result;
                        break;
                    }
                    /* Rewrite Self -> concrete type so named-init dispatch works.
                     * Also set resolved_sym to the global type symbol so the
                     * named-init dispatch below (which looks up resolved_sym)
                     * finds the type without depending on local scope. */
                    self_recv->name = ctx->enclosing_type_name;
                    /* In an interface default this name stands for Self (#1594). */
                    if (ctx->in_iface_default) self_recv->stands_for_self = true;
                    Iron_Symbol *concrete_sym =
                        iron_scope_lookup(ctx->global_scope, ctx->enclosing_type_name);
                    if (concrete_sym) {
                        self_recv->resolved_sym = concrete_sym;
                        self_recv->resolved_type = concrete_sym->type;
                        obj_type_mc = concrete_sym->type;
                    }
                }
            }

            /* Phase 85 INIT-08: named-init dispatch. When the method's
             * object is a bare IDENT resolving to SYM_TYPE AND <method> is
             * a named init on that type, handle the call as init dispatch:
             * arg-check against init params (skipping synth self), rewrite
             * the result type to the type's resolved type so a downstream
             * `val p: P = P.zero()` assignment does not see Void. Skip the
             * regular auto-static / instance-method resolver path which
             * would otherwise trigger MUT-04 on the synth mut self receiver
             * and leave result=Void. */
            if (mc->object && mc->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *obj_id_ni = (Iron_Ident *)mc->object;
                Iron_Symbol *obj_sym_ni = obj_id_ni->resolved_sym
                    ? obj_id_ni->resolved_sym
                    : (obj_id_ni->name
                        ? iron_scope_lookup(ctx->current_scope, obj_id_ni->name)
                        : NULL);
                if (obj_sym_ni && obj_sym_ni->sym_kind == IRON_SYM_TYPE &&
                    mc->method) {
                    Iron_MethodDecl *named_init = iron_find_init_by_name(
                        ctx, obj_id_ni->name, mc->method);
                    if (named_init) {
                        char what_ni[256];
                        snprintf(what_ni, sizeof(what_ni), "init '%s.%s'",
                                 obj_id_ni->name, mc->method);
                        report_private_member(ctx, named_init->is_pub,
                                              named_init->span, mc->span, true, what_ni);
                        int init_param_count = named_init->param_count > 0
                            ? named_init->param_count - 1 : 0;
                        if (mc->arg_count != init_param_count) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "init '%s.%s' expects %d argument(s), got %d",
                                     obj_id_ni->name, mc->method,
                                     init_param_count, mc->arg_count);
                            emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        } else {
                            for (int i = 0; i < mc->arg_count; i++) {
                                /* args were already check_expr'd at the top
                                 * of this case; re-check here is idempotent
                                 * (check_expr sets resolved_type once). */
                                Iron_Param *pp =
                                    (Iron_Param *)named_init->params[i + 1];
                                Iron_Type *pt = pp
                                    ? resolve_type_annotation(ctx, pp->type_ann)
                                    : NULL;
                                Iron_Type *at = check_parameter_value(ctx, &mc->args[i], pt, pp);
                                check_var_param_arg(ctx, pp, mc->args[i]);
                                note_integer_argument(mc->args[i], pp, pt);

                                if (at && pt &&
                                    at->kind != IRON_TYPE_ERROR &&
                                    pt->kind != IRON_TYPE_ERROR &&
                                    !types_assignable(pt, at) &&
                                    !is_int_literal_narrowing(pt, at, mc->args[i]) &&
            !literal_range_error(ctx, pt, at, mc->args[i])) {
                                    char msg[256];
                                    snprintf(msg, sizeof(msg),
                                             "init param '%s' expects '%s', got '%s'",
                                             pp && pp->name ? pp->name : "?",
                                             iron_type_to_string(pt, ctx->arena),
                                             iron_type_to_string(at, ctx->arena));
                                    emit_error(ctx, IRON_ERR_ARG_TYPE,
                                               mc->args[i]->span, msg, NULL);
                                }
                                if (is_int_literal_narrowing(pt, at, mc->args[i])) {
                                    ((Iron_IntLit *)mc->args[i])->resolved_type = pt;
                                }
                            }
                        }
                        result = obj_sym_ni->type;
                        mc->resolved_type = result;
                        break;
                    }
                }
            }

            /* Try to resolve the return type by finding the matching method decl.
             * This handles both auto-static (Math.sin) and instance method calls. */
            result = iron_type_make_primitive(IRON_TYPE_VOID);
            if (mc->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *obj_id = (Iron_Ident *)mc->object;
                const char *type_name_mc = NULL;
                /* Phase 20 PTR-06 (Plan 20-02a): when the receiver is `*T`, resolve the method against the pointee's
                 * ObjectDecl by treating the pointee as the effective
                 * receiver type for dispatch. mc->is_auto_deref was set
                 * earlier in this branch when the auto-deref kicked in. */
                Iron_Type *eff_recv_t = obj_id->resolved_type;
                /* `rc T` is an allocation policy on T, not a distinct method
                 * namespace: dispatch against the inner object, mirroring the
                 * unwrap the field-access path already performs. Without this,
                 * an rc receiver matches no arm below, type_name_mc stays NULL
                 * and the call keeps the VOID default above — so `val n =
                 * rc_val.method()` silently discards the result and emits a
                 * reference to an undeclared value. Placed before the pointer
                 * arm, matching resolve_type_annotation's ordering. */
                if (eff_recv_t && eff_recv_t->kind == IRON_TYPE_RC &&
                    eff_recv_t->rc.inner) {
                    eff_recv_t = eff_recv_t->rc.inner;
                }
                if (eff_recv_t && eff_recv_t->kind == IRON_TYPE_PTR &&
                    eff_recv_t->ptr.pointee) {
                    eff_recv_t = eff_recv_t->ptr.pointee;
                }
                if (obj_id->resolved_sym &&
                    obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE) {
                    /* Auto-static: receiver is the type itself */
                    type_name_mc = obj_id->name;
                } else if (eff_recv_t &&
                           eff_recv_t->kind == IRON_TYPE_OBJECT &&
                           eff_recv_t->object.decl) {
                    /* Instance method: receiver has object type (post-auto-deref
                     * for *T receivers). object.decl may be NULL for decl-less
                     * builtin object types (Box/Mutex/... synthesized when the
                     * stdlib stub is absent, e.g. LSP buffer mode) — those
                     * fall through with type_name_mc == NULL. */
                    type_name_mc = eff_recv_t->object.decl->name;
                } else if (eff_recv_t &&
                           eff_recv_t->kind == IRON_TYPE_STRING) {
                    /* String instance method: resolve via string.iron wrapper decls */
                    type_name_mc = "String";
                } else if (eff_recv_t &&
                           eff_recv_t->kind == IRON_TYPE_INT) {
                    /* Phase 78 FMT-01: Int instance method (e.g. n.to_string()).
                     * Resolve via int.iron wrapper decls (unconditionally prepended
                     * by build.c / check.c — parallel to string.iron). */
                    type_name_mc = "Int";
                } else if (eff_recv_t &&
                           eff_recv_t->kind == IRON_TYPE_INT32) {
                    /* Phase 78 FMT-02: Int32 instance method (e.g. n.to_string()).
                     * Int32.to_string is a distinct method, NOT a widening delegate
                     * through Int (CONTEXT.md: type-first design). */
                    type_name_mc = "Int32";
                } else if (eff_recv_t &&
                           eff_recv_t->kind == IRON_TYPE_FLOAT) {
                    /* Phase 78 FMT-03: Float instance method (e.g. f.to_string()).
                     * Resolve via float.iron wrapper decls. */
                    type_name_mc = "Float";
                } else if (obj_id->resolved_type &&
                           obj_id->resolved_type->kind == IRON_TYPE_ARRAY) {
                    /* Collection method: try extension method decls first,
                     * fall back to built-in heuristics for push/pop/len/etc. */
                    Iron_Type *arr_type = obj_id->resolved_type;
                    Iron_Type *ext_result = resolve_array_ext_method(ctx, mc, arr_type);
                    result = ext_result ? ext_result
                                        : check_array_builtin_call(ctx, mc, arr_type);

                    /* 2026-07 UNCHK-IDX: strict validation for the per-site
                     * unchecked indexing intrinsics (no-op for other names).
                     * Skipped when a user extension method shadows the name
                     * (precedence matches get/set). */
                    if (ext_result == NULL) {
                        check_unchecked_index_intrinsic(ctx, mc, arr_type);
                    }

                    /* Phase 56 Plan 02: Validate .push(arg) against elem type.
                     * Prevents silent miscompilation for narrowed mono collections
                     * (e.g. `var shapes = [Circle(1)]; shapes.push(Square(2))`).
                     * Fires when there's no explicit extension method decl (so we
                     * fell through to the builtin heuristic) and it's a single-arg
                     * push. */
                    if (ext_result == NULL && strcmp(mc->method, "push") == 0 &&
                        mc->arg_count == 1 && arr_type->array.elem) {
                        /* check_expr is idempotent — args were already checked at
                         * line 1407 above, so this just fetches the resolved type. */
                        Iron_Type *arg_type = check_expected(ctx, &mc->args[0], arr_type->array.elem, "the element", false);
                        /* `xs.push(1)` on a [UInt8]: the literal takes the
                         * element type, as an argument does (#676). */
                        if (arg_type && is_int_literal_narrowing(
                                arr_type->array.elem, arg_type, mc->args[0])) {
                            ((Iron_ExprNode *)mc->args[0])->resolved_type = arr_type->array.elem;
                            arg_type = arr_type->array.elem;
                        } else if (arg_type && literal_range_error(
                                       ctx, arr_type->array.elem, arg_type, mc->args[0])) {
                            arg_type = arr_type->array.elem;   /* reported */
                        }
                        if (arg_type &&
                            !push_type_compatible(arr_type->array.elem, arg_type)) {
                            /* iron_type_to_string returns "<object>" / "<interface>"
                             * for object/interface types, so we fetch the decl name
                             * directly to get Circle / Square / Shape in the message. */
                            const char *expected_s = type_display_name(
                                arr_type->array.elem, ctx->arena);
                            const char *actual_s = type_display_name(
                                arg_type, ctx->arena);
                            char msg[512];
                            snprintf(msg, sizeof(msg),
                                "cannot push value of type '%s' onto array of "
                                "element type '%s': the collection narrows to a "
                                "single concrete type",
                                actual_s, expected_s);
                            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, msg,
                                "to push mixed types, annotate the variable with "
                                "an interface array type, e.g. `var xs: [Shape] = ...`");
                        }
                    }

                    mc->resolved_type = result;
                    break;  /* skip decl scan — return type already resolved */
                } else if (eff_recv_t &&
                           eff_recv_t->kind == IRON_TYPE_INTERFACE &&
                           eff_recv_t->interface.decl) {
                    /* Interface dispatch: find the method in the interface's
                     * method signatures and resolve the return type (also
                     * through a pointer to an interface value). */
                    Iron_InterfaceDecl *iface_mc = eff_recv_t->interface.decl;
                    for (int mi = 0; mi < iface_mc->method_count; mi++) {
                        Iron_Node *msig = iface_mc->method_sigs[mi];
                        if (!msig || msig->kind != IRON_NODE_FUNC_DECL) continue;
                        Iron_FuncDecl *fd = (Iron_FuncDecl *)msig;
                        if (strcmp(fd->name, mc->method) != 0) continue;
                        if (!check_iface_value_call(ctx, mc, iface_mc, fd)) {
                            result = iron_type_make_primitive(IRON_TYPE_ERROR);
                            break;
                        }
                        check_iface_call_args(ctx, mc, iface_mc, fd);
                        if (iface_call_may_mutate(ctx, iface_mc, fd))
                            check_mutating_receiver(ctx, mc, mc->object);
                        if (fd->resolved_return_type) {
                            result = fd->resolved_return_type;
                        } else if (fd->return_type &&
                                   fd->return_type->kind == IRON_NODE_TYPE_ANNOTATION) {
                            /* Resolve return type from annotation; `Self`
                             * on an interface value is the interface. */
                            Iron_TypeAnnotation *rta = (Iron_TypeAnnotation *)fd->return_type;
                            const char *saved_enc = ctx->enclosing_type_name;
                            ctx->enclosing_type_name = iface_mc->name;
                            Iron_Type *resolved_rt = resolve_type_annotation(ctx, (Iron_Node *)rta);
                            ctx->enclosing_type_name = saved_enc;
                            if (resolved_rt) result = resolved_rt;
                        }
                        break;
                    }
                    mc->resolved_type = result;
                    break;
                } else if (obj_id->resolved_type &&
                           obj_id->resolved_type->kind == IRON_TYPE_ENUM &&
                           obj_id->resolved_type->enu.decl) {
                    /* Instance method on enum value */
                    type_name_mc = obj_id->resolved_type->enu.decl->name;
                }
                /* Generic method `x.m[A](...)` / `x.m(...)`: redirect to the
                 * instance method (cloned after the round that requests it). */
                if (type_name_mc && redirect_generic_method(ctx, mc, type_name_mc) < 0) {
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                bool method_found_mc = false;
                if (type_name_mc && ctx->program) {
                    int mc_n = 0;
                    Iron_MethodDecl **mc_cands = iron_method_index_methods(
                        tc_methods(ctx), type_name_mc, mc->method, &mc_n);
                    for (int i = 0; i < mc_n; i++) {
                        Iron_MethodDecl *md = mc_cands[i];
                        {
                            method_found_mc = true;
                            {
                                char what_m[256];
                                snprintf(what_m, sizeof(what_m), "%s '%s.%s'",
                                         md->is_init ? "init" : "method",
                                         md->type_name, md->method_name);
                                report_private_member(
                                    ctx,
                                    md->is_pub ||
                                        method_implements_interface(
                                            ctx, md->type_name, md->method_name),
                                    md->span, mc->span, true, what_m);
                            }
                            check_method_call_args(
                                ctx, mc, md,
                                obj_id->resolved_sym &&
                                obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE);
                            if (md->resolved_return_type) {
                                result = md->resolved_return_type;
                            }
                            /* Phase 80 MUT-04: if callee is a receiver-form method
                             * whose receiver binding was declared `mut`, require the
                             * caller's receiver expression to be rooted in a mutable
                             * binding. Non-ident receivers (chained calls, literals)
                             * are skipped — Phase 80 only enforces the ident-rooted
                             * case per CONTEXT.md. */
                            if (md->is_receiver_form && md->param_count > 0) {
                                Iron_Param *recv_p = (Iron_Param *)md->params[0];
                                if (recv_p && recv_p->is_mut_receiver) {
                                    /* The real receiver identifier depends on
                                     * the call form:
                                     *   Instance method  `x.m(...)`    -> obj_id
                                     *   Auto-static      `T.m(x, ...)` -> args[0]
                                     * obj_id is a TYPE symbol in the auto-static
                                     * case; its is_mutable is always false and
                                     * must not be used as the mutability check
                                     * (Phase 89/91 regression). Fall back to the
                                     * first argument when it is an ident. */
                                    Iron_Ident *recv_ident = NULL;
                                    if (obj_id->resolved_sym &&
                                        obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE) {
                                        if (mc->arg_count > 0 &&
                                            mc->args[0] &&
                                            mc->args[0]->kind == IRON_NODE_IDENT) {
                                            recv_ident = (Iron_Ident *)mc->args[0];
                                        }
                                    } else {
                                        recv_ident = obj_id;
                                    }
                                    if (recv_ident && recv_ident->resolved_sym &&
                                        recv_ident->resolved_sym->sym_kind != IRON_SYM_TYPE) {
                                        mark_requires_mutable(
                                            ctx, (Iron_Node *)recv_ident);
                                    }
                                    if (recv_ident)
                                        reject_narrowed_view_write(ctx, (Iron_Node *)recv_ident,
                                                                   mc->span);
                                    /* Through a pointer the pointer's var decides
                                     * (d.bump() with d: *unchecked T mutates the pointee). */
                                    Iron_Type *rit = recv_ident ? recv_ident->resolved_type : NULL;
                                    bool via_ptr = rit && rit->kind == IRON_TYPE_PTR;
                                    /* An rc handle reaches a shared object
                                     * whose fields may be written through any
                                     * handle, a `val` one included (manual
                                     * 6.3), so its methods may be called too. */
                                    bool via_rc = rit && (rit->kind == IRON_TYPE_RC ||
                                                          rit->kind == IRON_TYPE_WEAK_RC);
                                    if (via_ptr && !rit->ptr.is_unchecked) {
                                        emit_error(ctx, IRON_ERR_MUT_CALL_ON_VAL, mc->span,
                                                   "cannot call mutable method through a read-only pointer",
                                                   "pass the owner to a var parameter to mutate it");
                                    }
                                    if (!via_ptr && !via_rc &&
                                        recv_ident && recv_ident->resolved_sym &&
                                        recv_ident->resolved_sym->sym_kind != IRON_SYM_TYPE &&
                                        !recv_ident->resolved_sym->is_mutable) {
                                        char msg[256];
                                        snprintf(msg, sizeof(msg),
                                                 "cannot call mutable method '%s' on immutable binding '%s'",
                                                 mc->method ? mc->method : "?",
                                                 recv_ident->name ? recv_ident->name : "?");
                                        char mhelp2[256];
                                        snprintf(mhelp2, sizeof(mhelp2), "declare '%s' with var instead of val",
                                                 recv_ident->name ? recv_ident->name : "?");
                                        const char *ro = readonly_hint(
                                            ctx, recv_ident->resolved_type, mc->method);
                                        emit_error(ctx, IRON_ERR_MUT_CALL_ON_VAL,
                                                   mc->span, msg,
                                                   ro ? ro
                                                   : sym_is_loop_var(recv_ident->resolved_sym)
                                                       ? LOOP_VAR_MUT_HELP : mhelp2);
                                    }
                                    /* Phase 84 MUTTIER-02 E0239: readonly caller
                                     * calling a mutating callee (is_mut_receiver
                                     * AND NOT readonly/pure). The receiver-param
                                     * is_mut_receiver bit is the canonical "this
                                     * method writes self" signal established by
                                     * Plan 83-02 (synth setter=true). */
                                    bool callee_is_mutating =
                                        !md->is_readonly && !md->is_pure;
                                    if (ctx->in_readonly_method && callee_is_mutating) {
                                        char msg[256];
                                        snprintf(msg, sizeof(msg),
                                                 "cannot call mutating method '%s.%s' "
                                                 "from readonly context",
                                                 md->type_name, md->method_name);
                                        emit_error(ctx,
                                                   IRON_ERR_READONLY_CALLS_MUTATING,
                                                   mc->span, msg,
                                                   "a readonly method calls only readonly or pure methods: mark the callee readonly, or drop `readonly` here");
                                    }
                                }
                            }
                            /* Phase 84 MUTTIER-03 E0242: pure caller calling a
                             * non-pure callee. Applies to every method call from
                             * pure context regardless of receiver-mutability
                             * (pure can only call pure — readonly is not pure
                             * enough). Skip the synth-accessor getter special
                             * case: synth getters are retrofitted is_pure=true
                             * in Plan 84-01, so `self.pub_field` reads from a
                             * pure method already pass md->is_pure here. */
                            if (ctx->in_pure_method && !md->is_pure) {
                                char msg[256];
                                snprintf(msg, sizeof(msg),
                                         "cannot call non-pure method '%s.%s' "
                                         "from pure method",
                                         md->type_name, md->method_name);
                                emit_error(ctx, IRON_ERR_PURE_NON_PURE_CALL,
                                           mc->span, msg, NULL);
                            }
                            break;
                        }
                    }
                }
                /* B8 soundness fix: a call to a method that does not exist on
                 * a concrete user-object instance receiver used to be silently
                 * accepted with result type Void. Emit E0220. Scope is kept
                 * narrow on purpose:
                 *   - instance receivers only (auto-static Type.m dispatch,
                 *     enums, String/Int/Float wrappers untouched);
                 *   - concrete non-generic object decls only;
                 *   - the builtin nocopy/Box surfaces are dispatched by name
                 *     above and are excluded here. */
                if (!method_found_mc && type_name_mc && mc->method &&
                    !(obj_id->resolved_sym &&
                      obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE) &&
                    eff_recv_t && eff_recv_t->kind == IRON_TYPE_OBJECT &&
                    eff_recv_t->object.decl &&
                    eff_recv_t->object.decl->name &&
                    eff_recv_t->object.decl->generic_param_count == 0) {
                    static const char *const IRON_BUILTIN_OBJ_NS[] = {
                        "Box", "Mutex", "MutexGuard", "RWLock", "RWReadGuard",
                        "RWWriteGuard", "Channel", "FileHandle",
                    };
                    bool is_builtin_ns = false;
                    for (size_t bi = 0;
                         bi < sizeof(IRON_BUILTIN_OBJ_NS) /
                              sizeof(IRON_BUILTIN_OBJ_NS[0]); bi++) {
                        if (strcmp(eff_recv_t->object.decl->name,
                                   IRON_BUILTIN_OBJ_NS[bi]) == 0) {
                            is_builtin_ns = true;
                            break;
                        }
                    }
                    /* A call may also target a func-typed FIELD of the object
                     * (`btn.on_click()`); a field with the call's name is not
                     * a missing method. */
                    bool is_field_call = false;
                    {
                        Iron_ObjectDecl *od_ns = eff_recv_t->object.decl;
                        for (int fi = 0; fi < od_ns->field_count; fi++) {
                            Iron_Field *f = (Iron_Field *)od_ns->fields[fi];
                            if (f && f->name &&
                                strcmp(f->name, mc->method) == 0) {
                                is_field_call = true;
                                /* The call has the field's signature (#196). */
                                Iron_Type *fty = f->resolved_type;
                                if (fty && fty->kind == IRON_TYPE_FUNC) {
                                    if (mc->arg_count != fty->func.param_count) {
                                        char msg[256];
                                        snprintf(msg, sizeof(msg),
                                                 "expected %d argument(s), got %d",
                                                 fty->func.param_count, mc->arg_count);
                                        emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                                    }
                                    result = fty->func.return_type
                                             ? fty->func.return_type
                                             : iron_type_make_primitive(IRON_TYPE_VOID);
                                }
                                break;
                            }
                        }
                    }
                    if (!is_builtin_ns && !is_field_call &&
                        type_name_declared_twice(ctx, eff_recv_t->object.decl->name)) {
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    } else if (!is_builtin_ns && !is_field_call) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "no method '%s' on type '%s'",
                                 mc->method, eff_recv_t->object.decl->name);
                        emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span,
                                   msg, method_help(ctx, eff_recv_t->object.decl->name,
                                                    mc->method));
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    }
                } else if (!method_found_mc && mc->method &&
                           obj_id->resolved_sym &&
                           obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE &&
                           obj_id->resolved_type &&
                           obj_id->resolved_type->kind == IRON_TYPE_OBJECT &&
                           obj_id->resolved_type->object.decl &&
                           obj_id->resolved_type->object.decl->name &&
                           obj_id->resolved_type->object.decl->generic_param_count == 0 &&
                           (!result || result->kind == IRON_TYPE_VOID)) {
                    /* `Q.nothing(1)` on an object: a static call to a
                     * method the type does not declare was typed Void and
                     * failed later ("'Void' cannot be interpolated"), or
                     * passed when the value was unused (#1374). */
                    const char *tn = obj_id->resolved_type->object.decl->name;
                    char msg[256];
                    snprintf(msg, sizeof(msg), "no method '%s' on type '%s'", mc->method, tn);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               method_help(ctx, tn, mc->method));
                    for (int ai = 0; ai < mc->arg_count; ai++) check_expr(ctx, mc->args[ai]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                } else if (!method_found_mc && mc->method && obj_id->resolved_type &&
                           obj_id->resolved_type->kind == IRON_TYPE_ENUM &&
                           obj_id->resolved_type->enu.decl &&
                           !(obj_id->resolved_sym &&
                             obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE)) {
                    /* `d.flip()` on an enum value was typed Void and
                     * accepted: enums have no methods (manual 5.6). */
                    const char *en = obj_id->resolved_type->enu.decl->name
                                     ? obj_id->resolved_type->enu.decl->name : "?";
                    char msg[256], help[256];
                    snprintf(msg, sizeof(msg), "no method '%s' on enum '%s'", mc->method, en);
                    snprintf(help, sizeof(help),
                             "enums have no methods: call a function that takes the enum, "
                             "`%s(%s)`", mc->method, obj_id->name ? obj_id->name : "value");
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg, help);
                    for (int ai = 0; ai < mc->arg_count; ai++) check_expr(ctx, mc->args[ai]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                } else if (!method_found_mc && type_name_mc && mc->method &&
                           !(obj_id->resolved_sym &&
                             obj_id->resolved_sym->sym_kind == IRON_SYM_TYPE) &&
                           (strcmp(type_name_mc, "String") == 0 || strcmp(type_name_mc, "Int") == 0 ||
                            strcmp(type_name_mc, "Int32") == 0 || strcmp(type_name_mc, "Float") == 0) &&
                           !(strcmp(mc->method, "to_string") == 0 && mc->arg_count == 0)) {
                    /* The String, Int, Int32 and Float methods are the
                     * stdlib wrappers; a name none of them has is an error,
                     * not a call typed Void that fails later in the C. */
                    char msg[256];
                    snprintf(msg, sizeof(msg), "no method '%s' on type '%s'",
                             mc->method, type_name_mc);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               method_help(ctx, type_name_mc, mc->method));
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                }
            } else if (obj_type_mc &&
                       ((obj_type_mc->kind == IRON_TYPE_INTERFACE && obj_type_mc->interface.decl) ||
                        (obj_type_mc->kind == IRON_TYPE_RC && obj_type_mc->rc.inner &&
                         obj_type_mc->rc.inner->kind == IRON_TYPE_INTERFACE &&
                         obj_type_mc->rc.inner->interface.decl))) {
                /* Non-ident receiver of interface type (a field access such as
                 * `self.game.score()`, or a chained call): resolve the return
                 * type from the interface signature, mirroring the ident arm.
                 * Without this the call kept the VOID default, so the emitted
                 * C never declared the result variable. A `shared` handle to
                 * an interface value (`xs[0].take()` with xs: [shared Taker])
                 * dispatches the same way (#1202). */
                Iron_InterfaceDecl *iface_ni = obj_type_mc->kind == IRON_TYPE_RC
                    ? obj_type_mc->rc.inner->interface.decl
                    : obj_type_mc->interface.decl;
                bool found_ni = false;
                for (int mi = 0; mi < iface_ni->method_count; mi++) {
                    Iron_Node *msig = iface_ni->method_sigs[mi];
                    if (!msig || msig->kind != IRON_NODE_FUNC_DECL) continue;
                    Iron_FuncDecl *fd = (Iron_FuncDecl *)msig;
                    if (!fd->name || !mc->method || strcmp(fd->name, mc->method) != 0)
                        continue;
                    found_ni = true;
                    if (!check_iface_value_call(ctx, mc, iface_ni, fd)) {
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        break;
                    }
                    check_iface_call_args(ctx, mc, iface_ni, fd);
                    if (iface_call_may_mutate(ctx, iface_ni, fd))
                        check_mutating_receiver(ctx, mc, mc->object);
                    if (fd->resolved_return_type) {
                        result = fd->resolved_return_type;
                    } else if (fd->return_type &&
                               fd->return_type->kind == IRON_NODE_TYPE_ANNOTATION) {
                        const char *saved_enc = ctx->enclosing_type_name;
                        ctx->enclosing_type_name = iface_ni->name;
                        Iron_Type *resolved_rt =
                            resolve_type_annotation(ctx, fd->return_type);
                        ctx->enclosing_type_name = saved_enc;
                        if (resolved_rt) result = resolved_rt;
                    }
                    break;
                }
                if (!found_ni && mc->method) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "no method '%s' on interface '%s'",
                             mc->method, iface_ni->name ? iface_ni->name : "?");
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               iface_method_help(ctx, iface_ni, mc->method));
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                }
            } else if (obj_type_mc &&
                       (obj_type_mc->kind == IRON_TYPE_OBJECT ||
                        (obj_type_mc->kind == IRON_TYPE_RC && obj_type_mc->rc.inner &&
                         obj_type_mc->rc.inner->kind == IRON_TYPE_OBJECT)) &&
                       (obj_type_mc->kind == IRON_TYPE_RC ? obj_type_mc->rc.inner : obj_type_mc)->object.decl &&
                       (obj_type_mc->kind == IRON_TYPE_RC ? obj_type_mc->rc.inner : obj_type_mc)->object.decl->name &&
                       ctx->program) {
                /* Non-ident receiver of object type (`self.ball.hp()`): resolve
                 * the return type from the method decl, as the ident arm does.
                 * An rc handle reached the same way (`rs[0].get()`) dispatches
                 * on the object it holds, as an rc binding does. */
                bool via_rc_ni = obj_type_mc->kind == IRON_TYPE_RC;
                Iron_Type *obj_ni = via_rc_ni ? obj_type_mc->rc.inner : obj_type_mc;
                const char *type_name_ni = obj_ni->object.decl->name;
                /* A func typed field called through the receiver (#196). */
                {
                    Iron_ObjectDecl *od_ni = obj_ni->object.decl;
                    for (int fi = 0; fi < od_ni->field_count; fi++) {
                        Iron_Field *f = (Iron_Field *)od_ni->fields[fi];
                        if (!f || !f->name || !mc->method || strcmp(f->name, mc->method) != 0)
                            continue;
                        Iron_Type *fty = f->resolved_type;
                        if (!fty || fty->kind != IRON_TYPE_FUNC) break;
                        if (mc->arg_count != fty->func.param_count) {
                            char msg[256];
                            snprintf(msg, sizeof(msg), "expected %d argument(s), got %d",
                                     fty->func.param_count, mc->arg_count);
                            emit_error(ctx, IRON_ERR_ARG_COUNT, mc->span, msg, NULL);
                        }
                        result = fty->func.return_type
                                 ? fty->func.return_type
                                 : iron_type_make_primitive(IRON_TYPE_VOID);
                        break;
                    }
                }
                /* A generic method on such a receiver (`make().m(x)`): the
                 * instance, as for an identifier receiver; the template's
                 * own signature names its type parameters. */
                if (redirect_generic_method(ctx, mc, type_name_ni) < 0) {
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    mc->resolved_type = result;
                    break;
                }
                int ni_n = 0;
                Iron_MethodDecl **ni_cands = iron_method_index_methods(
                    tc_methods(ctx), type_name_ni, mc->method, &ni_n);
                for (int i = 0; i < ni_n; i++) {
                    Iron_MethodDecl *md = ni_cands[i];
                    check_method_call_args(ctx, mc, md, false);
                    /* `cs[0].bump()`, `p.inner.bump()`: a method that writes
                     * self needs a mutable path to the receiver, as the
                     * identifier receiver above does. */
                    if (!via_rc_ni &&
                        md->is_receiver_form && md->param_count > 0 && !md->is_readonly &&
                        !md->is_pure && md->params[0] &&
                        ((Iron_Param *)md->params[0])->is_mut_receiver)
                        check_mutating_receiver(ctx, mc, mc->object);
                    if (md->resolved_return_type) {
                        result = md->resolved_return_type;
                    } else if (md->return_type &&
                               md->return_type->kind == IRON_NODE_TYPE_ANNOTATION) {
                        Iron_Type *resolved_rt =
                            resolve_type_annotation(ctx, md->return_type);
                        if (resolved_rt) result = resolved_rt;
                    }
                    break;
                }
            } else if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_STRING) {
                /* Non-ident receiver with String type (e.g. string literal, interp string,
                 * or chained method call): resolve via string.iron wrapper decls. */
                bool found_str = false;
                if (ctx->program) {
                    Iron_MethodDecl *md =
                        iron_method_index_find(tc_methods(ctx), "String", mc->method, NULL);
                    if (md) {
                        check_method_call_args(ctx, mc, md, false);
                        if (md->resolved_return_type) {
                            result = md->resolved_return_type;
                        }
                        found_str = true;
                    }
                }
                if (!found_str && ctx->program && mc->method) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "no method '%s' on type 'String'", mc->method);
                    emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                               method_help(ctx, "String", mc->method));
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                }
            } else if (obj_type_mc && (obj_type_mc->kind == IRON_TYPE_INT   ||
                                        obj_type_mc->kind == IRON_TYPE_INT32 ||
                                        obj_type_mc->kind == IRON_TYPE_FLOAT)) {
                /* Phase 78 FMT-01/02/03: non-ident receiver with primitive numeric type.
                 * Covers integer/float literals as receivers (42.to_string()) and
                 * chained calls ((a + b).to_string()). */
                const char *tn =
                    (obj_type_mc->kind == IRON_TYPE_INT)   ? "Int"   :
                    (obj_type_mc->kind == IRON_TYPE_INT32) ? "Int32" :
                                                              "Float";
                if (ctx->program) {
                    Iron_MethodDecl *md =
                        iron_method_index_find(tc_methods(ctx), tn, mc->method, NULL);
                    if (md) {
                        check_method_call_args(ctx, mc, md, false);
                        if (md->resolved_return_type) {
                            result = md->resolved_return_type;
                        }
                    }
                }
            } else if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_ARRAY) {
                /* Non-ident receiver with Array type (e.g. chained method call
                 * like arr.map(...).filter(...)): resolve via extension methods. */
                Iron_Type *ext_result = resolve_array_ext_method(ctx, mc, obj_type_mc);
                result = ext_result ? ext_result
                                    : check_array_builtin_call(ctx, mc, obj_type_mc);

                /* 2026-07 UNCHK-IDX: mirror the ident-receiver arm's strict
                 * validation for chained array receivers. */
                if (ext_result == NULL) {
                    check_unchecked_index_intrinsic(ctx, mc, obj_type_mc);
                }

                /* Phase 56 Plan 02: Mirror push arg validation for chained receivers. */
                if (ext_result == NULL && strcmp(mc->method, "push") == 0 &&
                    mc->arg_count == 1 && obj_type_mc->array.elem) {
                    Iron_Type *arg_type = check_expected(ctx, &mc->args[0],
                                                         obj_type_mc->array.elem,
                                                         "the element", false);
                    if (arg_type && is_int_literal_narrowing(
                            obj_type_mc->array.elem, arg_type, mc->args[0])) {
                        ((Iron_ExprNode *)mc->args[0])->resolved_type = obj_type_mc->array.elem;
                        arg_type = obj_type_mc->array.elem;
                    }
                    if (arg_type &&
                        !push_type_compatible(obj_type_mc->array.elem, arg_type)) {
                        const char *expected_s = type_display_name(
                            obj_type_mc->array.elem, ctx->arena);
                        const char *actual_s = type_display_name(
                            arg_type, ctx->arena);
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                            "cannot push value of type '%s' onto chained array "
                            "result of element type '%s'",
                            actual_s, expected_s);
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->span, msg, NULL);
                    }
                }
            } else if (obj_type_mc && obj_type_mc->kind == IRON_TYPE_ENUM &&
                       obj_type_mc->enu.decl && mc->method) {
                /* `ds[0].flip()`, `Dir.North.flip()`: enums have no methods
                 * (manual 5.6); the call was typed Void and accepted. */
                char msg[256];
                snprintf(msg, sizeof(msg), "no method '%s' on enum '%s'", mc->method,
                         obj_type_mc->enu.decl->name ? obj_type_mc->enu.decl->name : "?");
                emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, mc->span, msg,
                           "enums have no methods: call a function that takes the enum");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            /* `x.to_string()` for every numeric type and Bool. Only Int,
             * Int32 and Float declare it (stdlib/int.iron, float.iron); on
             * the other types the call typed as Void. It formats exactly
             * like interpolation, so "{x}" and x.to_string() agree. */
            if ((!result || result->kind == IRON_TYPE_VOID) && mc->method &&
                strcmp(mc->method, "to_string") == 0 && mc->arg_count == 0 &&
                mc->object) {
                Iron_Type *recv_ts = ((Iron_ExprNode *)mc->object)->resolved_type;
                if (recv_ts && (iron_type_is_integer(recv_ts) ||
                                iron_type_is_float(recv_ts) ||
                                recv_ts->kind == IRON_TYPE_BOOL)) {
                    result = iron_type_make_primitive(IRON_TYPE_STRING);
                    mc->is_builtin_to_string = true;
                }
            }
            mc->resolved_type = result;

            check_readonly_io_call(ctx, mc);
            break;
        }

        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)node;
            if (fa->object && fa->object->kind == IRON_NODE_IDENT) {
                const char *ns = ((Iron_Ident *)fa->object)->name;
                if (ns && (!strcmp(ns, "Target") || !strcmp(ns, "CpuFeature")) && !tc_lookup(ctx, ns)) {
                    if (!strcmp(ns, "Target") && ctx->program) {
                        if (!strcmp(fa->field, "arch")) fa->target_text = ctx->program->target_arch;
                        if (!strcmp(fa->field, "os")) fa->target_text = ctx->program->target_os;
                        if (fa->target_text) {
                            result = iron_type_make_primitive(IRON_TYPE_STRING);
                            fa->resolved_type = result;
                            break;
                        }
                    }
                    if (!strcmp(ns, "Target") && !strcmp(fa->field, "simd_bytes"))
                        fa->simd_query = IRON_INTR_TARGET_WIDTH;
                    if (!strcmp(ns, "Target") && !strcmp(fa->field, "cacheline"))
                        fa->simd_query = IRON_INTR_TARGET_CACHELINE;
                    if (!strcmp(ns, "CpuFeature")) {
                        static const char *const features[] = {
                            "Sse2", "Ssse3", "Avx2", "Avx512bw", "Neon", "Pmull", "Simd128", "Pclmul"
                        };
                        for (unsigned i = 0; i < sizeof(features)/sizeof(features[0]); i++)
                            if (!strcmp(features[i], fa->field)) fa->simd_query = -(int)(1u << i);
                    }
                    if (!fa->simd_query)
                        emit_error(ctx, IRON_ERR_NO_SUCH_METHOD, fa->span, "unknown target property or CPU feature", NULL);
                    result = iron_type_make_primitive(fa->simd_query ? IRON_TYPE_INT : IRON_TYPE_ERROR);
                    fa->resolved_type = result;
                    break;
                }
            }
            if (fa->reflected_field) {
                emit_error(ctx, IRON_ERR_REFLECTION_CONTEXT, fa->span,
                           "reflected field access is only valid during compile-time field expansion",
                           "use value.(f) inside `comptime for f in fields(T)`");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                fa->resolved_type = result;
                break;
            }
            Iron_Type *obj_type = check_expr(ctx, fa->object);

            if (!obj_type || obj_type->kind == IRON_TYPE_ERROR) {
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                fa->resolved_type = result;
                break;
            }

            /* Phase 85 INIT-05 E0246: reading self.<field> inside an init
             * body while the field is still in unassigned_fields is a
             * read-before-assign. Fires BEFORE the pub-access rewrite below
             * so the message is specific to init flow rather than a generic
             * accessor-dispatch error. Suppressed when this FIELD_ACCESS
             * node is the immediate target of an enclosing assignment
             * (`self.x = ...` is a write, not a read). */
            if (ctx->in_init_method && fa->object &&
                fa->object->kind == IRON_NODE_IDENT && fa->field &&
                ctx->cur_assign_target != (Iron_Node *)fa) {
                Iron_Ident *fo = (Iron_Ident *)fa->object;
                if (fo->name && strcmp(fo->name, "self") == 0 &&
                    ctx->unassigned_fields &&
                    shget(ctx->unassigned_fields, fa->field) == 1) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "field '%s' read before assignment in init",
                             fa->field);
                    emit_error(ctx, IRON_ERR_INIT_READ_BEFORE_ASSIGN,
                               fa->span, msg, NULL);
                }
            }

            /* Phase 27 POL-08 (Plan 27-02): direct field access on a weak rc
             * receiver is forbidden — weak rc references may point at a
             * destructed payload. E0299 IRON_ERR_WEAK_RC_DEREF emits with
             * the locked GA4 hint. Placed BEFORE the rc unwrap so the
             * weak-side path short-circuits without surfacing irrelevant
             * follow-on diagnostics. */
            if (obj_type->kind == IRON_TYPE_WEAK_RC) {
                emit_error(ctx, IRON_ERR_WEAK_RC_DEREF, fa->span,
                           "cannot dereference `weak T` directly",
                           "use `.shared()` to obtain a strong reference;"
                           " check for null before dereferencing");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                fa->resolved_type = result;
                break;
            }

            /* Unwrap rc pointer types to access the inner object type.
             * heap types already expose the inner object type directly (IRON_NODE_HEAP
             * sets resolved_type to the inner construct type, not an RC wrapper). */
            if (obj_type->kind == IRON_TYPE_RC) {
                obj_type = obj_type->rc.inner;
            }

            /* Phase 20 PTR-06 (Plan 20-02a): auto-deref through `*T` /
             * `*unchecked T` receivers. Single-level only per CONTEXT.md lock —
             * if the pointee is itself a pointer, emit an error and bail.
             * `?*T` flow-typing narrowing reuses the existing nullable
             * pipeline upstream of this handler: when an `if p != null`
             * branch narrows IRON_TYPE_NULLABLE{IRON_TYPE_PTR} to its
             * inner IRON_TYPE_PTR via narrowing_set, the IDENT lookup at
             * 1645 returns the PTR type, and we land here naturally. */
            if (reject_opaque_access(ctx, obj_type, fa->span)) {
                result = fa->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            if (obj_type->kind == IRON_TYPE_PTR) {
                if (obj_type->ptr.pointee &&
                    obj_type->ptr.pointee->kind == IRON_TYPE_PTR) {
                    emit_error(ctx, IRON_ERR_PTR_NULL_DEREF, fa->span,
                               "multi-level auto-deref through '**T' is not "
                               "supported in checked regime",
                               "use explicit dereference (Phase 25 Ptr.deref) "
                               "or unwrap one level first");
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    fa->resolved_type = result;
                    break;
                }
                obj_type = obj_type->ptr.pointee;
                fa->is_auto_deref = true;
            }

            if (!obj_type || obj_type->kind != IRON_TYPE_OBJECT) {
                if (obj_type && obj_type->kind == IRON_TYPE_NULLABLE) {
                    emit_error(ctx, IRON_ERR_NULLABLE_ACCESS, fa->span,
                               "cannot access field of nullable type without null check",
                               "Check for null before accessing");
                } else if (obj_type && obj_type->kind != IRON_TYPE_ERROR) {
                    /* Only objects have fields; `xs.count` on a list used to
                     * pass silently and fail in the generated C. */
                    char msg[256];
                    snprintf(msg, sizeof(msg), "type '%s' has no field '%s'",
                             iron_type_to_string(obj_type, ctx->arena),
                             fa->field ? fa->field : "?");
                    emit_error(ctx, IRON_ERR_NO_SUCH_FIELD, fa->span, msg,
                               obj_type->kind == IRON_TYPE_ARRAY
                                   ? "use .len() for the element count" : NULL);
                }
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                fa->resolved_type = result;
                break;
            }

            /* od may be NULL for decl-less builtin object types (Box/Mutex/
             * ... synthesized when the stdlib stub is absent, e.g. LSP buffer
             * mode); treat that as "no such field" instead of dereferencing. */
            Iron_ObjectDecl *od = obj_type->object.decl;
            if (od && task_representation_name(od->name)) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fa->span, "task handles are opaque",
                           "await the handle or move it with take()");
                fa->resolved_type = result = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            Iron_Type *field_type = NULL;
            Iron_Field *matched_field = NULL;
            for (int i = 0; od && i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                if (f && f->name && strcmp(f->name, fa->field) == 0) {
                    field_type    = resolve_type_annotation(ctx, f->type_ann);
                    matched_field = f;
                    break;
                }
            }

            /* A field the library keeps to itself is not read through
             * reflection either (`x.(f)`, a generated access). */
            if (matched_field &&
                !report_library_private_field(ctx, od, matched_field, fa->span, false) &&
                !ctx->in_synth_accessor && !fa->is_generated) {
                char what_f[256];
                snprintf(what_f, sizeof(what_f), "field '%s' of '%s'",
                         matched_field->name, od->name ? od->name : "?");
                report_private_member(ctx, matched_field->is_pub,
                                      matched_field->span, fa->span, true, what_f);
            }
            if (!field_type && od && type_name_declared_twice(ctx, od->name)) {
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
            } else if (!field_type) {
                /* Name the type and offer the closest field; the message
                 * used to end in "on type" with no name. */
                const char *tname = od && od->name ? od->name
                                  : iron_type_to_string(obj_type, ctx->arena);
                const char *fnames[256]; int fn = 0;
                for (int i = 0; od && i < od->field_count && fn < 256; i++) {
                    Iron_Field *f = (Iron_Field *)od->fields[i];
                    if (f && f->name) fnames[fn++] = f->name;
                }
                char msg[256];
                snprintf(msg, sizeof(msg), "no field '%s' on type '%s'",
                         fa->field ? fa->field : "?", tname);
                emit_error(ctx, IRON_ERR_NO_SUCH_FIELD, fa->span, msg,
                           fa->field ? names_help(ctx, "fields", tname, fnames, fn, fa->field)
                                     : NULL);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
            } else {
                result = field_type;
                /* A field path narrowed by a null check or type test (#200). */
                const char *fkey = narrowing_key(ctx, node);
                Iron_Type *fnarrow = fkey ? narrowing_get(ctx, fkey) : NULL;
                if (fnarrow) result = fnarrow;
            }
            fa->resolved_type = result;
            /* Phase 83-02 ACCESS-05: flag pub-field reads so HIR can lower
             * them as method calls against the synthesized getter. Default
             * stays false for non-pub fields, preserving the direct-load
             * path (pure-superset guard).
             *
             * Suppressed inside synth accessor bodies — the synth getter's
             * `return self.field` must remain a direct load, otherwise HIR
             * would infinitely re-dispatch through the same getter.
             *
             * NOTE: this fires for every FIELD_ACCESS the typechecker sees,
             * including the LHS of an assignment. The assign handler below
             * may further set Iron_AssignStmt.is_pub_setter on the parent
             * AssignStmt; when is_pub_setter is true, HIR ignores the
             * target's is_pub_access (the target is never lowered — the
             * assign is lowered as set_<field>(value) directly). */
            fa->is_pub_access = (!ctx->in_synth_accessor &&
                                 matched_field && matched_field->is_pub &&
                                 !pub_fields_in_place(od));
            break;
        }

        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)node;
            Iron_Type *expd = take_expected(ctx, node);

            if (reject_task_representation(ctx, ce->type_name, ce->span)) {
                ce->resolved_type = result = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            /* Phase 85 INIT-14 E0251: inside an init body, constructing an
             * instance of the enclosing type is delegation and is rejected.
             * Fires before the sym lookup so even an anonymous init that
             * doesn't otherwise resolve still surfaces this diagnostic.
             * Fall through after emit so arg-type errors still surface. */
            if (ctx->in_init_method && ctx->current_method_type &&
                ce->type_name &&
                strcmp(ce->type_name, ctx->current_method_type) == 0) {
                emit_error(ctx, IRON_ERR_INIT_DELEGATION, ce->span,
                           "init cannot delegate to another init of the "
                           "enclosing type",
                           NULL);
            }

            /* Runtime-backed stdlib containers are constructed like any
             * object (`Channel[Int](4)`, `Mutex[Int](0)`, `Box(v)`,
             * `Arena(65536)`). The pipeline already lowers the namespace
             * method call that used to spell these (`Channel.new(4)`), so
             * the construct is type-checked as that call and lowered
             * through it; `desugared` carries the synthetic node. */
            if (ce->type_name && ctor_desugar_method(ce->type_name)) {
                result = check_container_construct(ctx, ce->type_name,
                                                   ce->generic_args, ce->generic_arg_count,
                                                   ce->args, ce->arg_count, ce->span,
                                                   &ce->desugared, expd, NULL);
                ce->resolved_type = result;
                break;
            }

            Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, ce->type_name);
            /* User generic object `C[A](...)`: construct the instance. */
            if (sym && sym->decl_node && ctx->program &&
                iron_generics_is_template(tc_objects(ctx), sym->decl_node)) {
                Iron_ObjectDecl *god = (Iron_ObjectDecl *)sym->decl_node;
                Iron_Type *gargs[16] = {0};
                int gn = god->generic_param_count;
                const char *mangled = NULL;
                if (gn > 0 && gn <= 16) {
                    bool all = true;
                    if (ce->generic_arg_count == gn) {
                        for (int gi = 0; gi < gn; gi++) {
                            Iron_Node *ga = type_ann_from_expr(ctx, ce->generic_args[gi]);
                            gargs[gi] = ga ? resolve_type_annotation(ctx, ga) : NULL;
                        }
                    } else {
                        infer_object_generic_args(ctx, god, ce->args, ce->arg_count, gargs);
                        prefer_expected_instance(ctx, sym->decl_node, expd, ce->args,
                                                 ce->arg_count, gargs, gn);
                        bind_from_expected_instance(sym->decl_node, expd, gargs, gn);
                    }
                    for (int gi = 0; gi < gn; gi++) if (!gargs[gi]) all = false;
                    if (!all) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "cannot infer the type arguments of '%s'",
                                 ce->type_name);
                        if (!any_arg_failed(ce->args, ce->arg_count))
                            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ce->span, msg,
                                       "write them explicitly, e.g. C[Int](x)");
                    } else if (!reject_void_binding(ctx, gargs, gn, ce->span)) {
                        int errs_before = ctx->diags->error_count;
                        check_generic_constraints(ctx, god->generic_params, gn, gargs, gn, ce->span);
                        if (ctx->diags->error_count == errs_before)
                            mangled = iron_generics_request(sym->decl_node, gargs, gn, ctx->arena);
                    }
                }
                Iron_Symbol *isym = mangled ? iron_scope_lookup(ctx->global_scope, mangled) : NULL;
                if (!isym) {
                    for (int ai = 0; ai < ce->arg_count; ai++) check_expr(ctx, ce->args[ai]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    ce->resolved_type = result;
                    break;
                }
                ce->type_name = mangled;
                ce->generic_args = NULL;
                ce->generic_arg_count = 0;
                sym = isym;
            }
            if (!sym) {
                char msg[256];
                snprintf(msg, sizeof(msg), "unknown type or function '%s'", ce->type_name);
                emit_error(ctx, IRON_ERR_NOT_CALLABLE, ce->span, msg, NULL);
                for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                ce->resolved_type = result;
                break;
            }

            if (sym->sym_kind == IRON_SYM_TYPE) {
                /* PROT-04 rewrite (rank 6, AUDIT-01): sym->decl_node for a
                 * SYM_TYPE may be InterfaceDecl, EnumDecl, or NULL for builtins.
                 * Guard before the concrete Iron_ObjectDecl cast and bail with
                 * a diagnostic for the non-object case. */
                if (!sym->decl_node ||
                    sym->decl_node->kind != IRON_NODE_OBJECT_DECL) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "type '%s' is not constructible", ce->type_name);
                    emit_error(ctx, IRON_ERR_NOT_CALLABLE, ce->span, msg, NULL);
                    for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    ce->resolved_type = result;
                    break;
                }
                /* HARD-10 REPLACE (audit row typecheck.c:1887):
                 * guard above at line 1898 already handles IRON_NODE_ERROR /
                 * non-OBJECT_DECL cases gracefully — the former assert is now
                 * redundant and its role has been promoted to the explicit
                 * guard, so no runtime abort can fire here. */
                Iron_ObjectDecl *od = (Iron_ObjectDecl *)sym->decl_node;
                int field_count = od->field_count;

                report_private_field_construction(ctx, od, ce->span);
                if (ce->arg_count != field_count) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "object '%s' has %d field(s), but %d argument(s) given",
                             ce->type_name, field_count, ce->arg_count);
                    emit_error(ctx, IRON_ERR_ARG_COUNT, ce->span, msg, NULL);
                    for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                } else {
                    for (int i = 0; i < ce->arg_count; i++) {
                        Iron_Field *fld = (Iron_Field *)od->fields[i];
                        Iron_Type *fld_t = resolve_type_annotation(ctx, fld->type_ann);
                        Iron_Type *arg_t = check_field_value(ctx, od->name, fld, &ce->args[i], fld_t, fld->name);
                        if (arg_t && fld_t &&
                            arg_t->kind  != IRON_TYPE_ERROR &&
                            fld_t->kind  != IRON_TYPE_ERROR &&
                            !types_assignable(fld_t, arg_t) &&
                            !is_int_literal_narrowing(fld_t, arg_t, ce->args[i]) &&
            !literal_range_error(ctx, fld_t, arg_t, ce->args[i])) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "field '%s' expects '%s', got '%s'",
                                     fld->name,
                                     iron_type_to_string(fld_t, ctx->arena),
                                     iron_type_to_string(arg_t, ctx->arena));
                            emit_error(ctx, IRON_ERR_ARG_TYPE, ce->args[i]->span, msg, NULL);
                        }
                        /* Narrow literal args to match field type */
                        if (is_int_literal_narrowing(fld_t, arg_t, ce->args[i])) {
                            ((Iron_IntLit *)ce->args[i])->resolved_type = fld_t;
                        }
                    }
                }
                /* Check generic constraints on type construction */
                if (od->generic_param_count > 0 && od->generic_params &&
                    ce->generic_arg_count > 0 && ce->generic_args) {
                    Iron_Type *concrete[16];
                    int gc = od->generic_param_count < 16 ? od->generic_param_count : 16;
                    int ac = ce->generic_arg_count < gc ? ce->generic_arg_count : gc;
                    for (int gi = 0; gi < gc; gi++) {
                        concrete[gi] = NULL;
                        if (gi < ac && ce->generic_args[gi]) {
                            concrete[gi] = resolve_type_annotation(ctx, ce->generic_args[gi]);
                        }
                    }
                    check_generic_constraints(ctx, od->generic_params, od->generic_param_count,
                                              concrete, gc, ce->span);
                }
                result = sym->type;
            } else if (sym->sym_kind == IRON_SYM_FUNCTION) {
                Iron_Type *ft = sym->type;
                if (ft && ft->kind == IRON_TYPE_FUNC) {
                    if (ce->arg_count != ft->func.param_count) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "expected %d argument(s), got %d",
                                 ft->func.param_count, ce->arg_count);
                        emit_error(ctx, IRON_ERR_ARG_COUNT, ce->span, msg, NULL);
                    }
                    result = ft->func.return_type
                             ? ft->func.return_type
                             : iron_type_make_primitive(IRON_TYPE_VOID);
                } else {
                    result = iron_type_make_primitive(IRON_TYPE_VOID);
                }
                for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
            } else {
                emit_error(ctx, IRON_ERR_NOT_CALLABLE, ce->span,
                           "expression is not a type or function", NULL);
                for (int i = 0; i < ce->arg_count; i++) check_expr(ctx, ce->args[i]);
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            ce->resolved_type = result;
            break;
        }

        case IRON_NODE_IS: {
            Iron_IsExpr *ie = (Iron_IsExpr *)node;
            Iron_Type *ot = check_expr(ctx, ie->expr);
            result = iron_type_make_primitive(IRON_TYPE_BOOL);
            ie->resolved_type = result;
            if (!ie->type_name || strcmp(ie->type_name, "Null") == 0) break;
            /* A type test (#179): `x is T` for an object or interface T.
             * On an interface value it tests the tag; on a concrete value
             * it is known at compile time. */
            Iron_Symbol *ts = iron_scope_lookup(ctx->global_scope, ie->type_name);
            Iron_Type *tt = (ts && (ts->sym_kind == IRON_SYM_TYPE ||
                                    ts->sym_kind == IRON_SYM_INTERFACE)) ? ts->type : NULL;
            if (!tt || (tt->kind != IRON_TYPE_OBJECT && tt->kind != IRON_TYPE_INTERFACE)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "`is %s`: a type test needs an object or interface type",
                         ie->type_name);
                emit_error(ctx, IRON_ERR_UNSUPPORTED_TYPE_TEST, ie->span, msg,
                           "for null checks use `x is Null`, `x == null` or `x != null`");
                break;
            }
            ie->target_type = tt;
            if (!ot || ot->kind == IRON_TYPE_ERROR) break;
            Iron_Type *base = ot->kind == IRON_TYPE_NULLABLE ? ot->nullable.inner : ot;
            if (base && base->kind == IRON_TYPE_INTERFACE && base->interface.decl) {
                /* An object that does not implement the interface can never
                 * be held by it. */
                if (tt->kind == IRON_TYPE_OBJECT &&
                    !object_implements(tt->object.decl, base->interface.decl->name)) {
                    char msg[320];
                    snprintf(msg, sizeof(msg),
                             "'%s' does not implement '%s', so this test is never true",
                             ie->type_name, base->interface.decl->name);
                    emit_error(ctx, IRON_ERR_UNSUPPORTED_TYPE_TEST, ie->span, msg, NULL);
                }
                break;
            }
            if (base && base->kind == IRON_TYPE_OBJECT && base->object.decl &&
                ot->kind != IRON_TYPE_NULLABLE) {
                bool yes = tt->kind == IRON_TYPE_OBJECT
                    ? tt->object.decl == base->object.decl
                    : object_implements(base->object.decl,
                                        tt->interface.decl ? tt->interface.decl->name : "");
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "'%s' is known here: this test is always %s",
                         base->object.decl->name ? base->object.decl->name : "?",
                         yes ? "true" : "false");
                emit_warning(ctx, IRON_WARN_CONSTANT_TYPE_TEST, ie->span, msg, NULL);
                break;
            }
            {
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "`is %s` needs an interface or object value, got '%s'",
                         ie->type_name, iron_type_to_string(ot, ctx->arena));
                emit_error(ctx, IRON_ERR_UNSUPPORTED_TYPE_TEST, ie->span, msg, NULL);
            }
            break;
        }

        case IRON_NODE_INDEX: {
            Iron_IndexExpr *idx_e = (Iron_IndexExpr *)node;
            /* `Simd[UInt8, 16]` where a value goes (#1506). Every use the
             * checker takes as a type has been read before this point; the
             * resolver gave the name no symbol, so this is the error. */
            if (idx_e->object && idx_e->object->kind == IRON_NODE_IDENT &&
                SIMD_NAME_START(((Iron_Ident *)idx_e->object)->name) &&
                is_simd_type_base(idx_e->object)) {
                Iron_Node *ann = type_ann_from_expr(ctx, node);
                Iron_Type *t = ann ? resolve_type_annotation(ctx, ann) : NULL;
                if (!t || t->kind != IRON_TYPE_ERROR) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "'%s' is a type, not a value",
                             t && t->kind == IRON_TYPE_SIMD ? iron_type_to_string(t, ctx->arena)
                                                            : ((Iron_Ident *)idx_e->object)->name);
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, idx_e->span, msg, NULL);
                }
                result = idx_e->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            rc_list_unwrap_expr(ctx, &idx_e->object);
            Iron_Type *obj_type = check_expr(ctx, idx_e->object);
            Iron_Type *idx_type = check_expr(ctx, idx_e->index);

            if (reject_opaque_access(ctx, obj_type, idx_e->span)) {
                result = idx_e->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            if (obj_type && obj_type->kind == IRON_TYPE_ARRAY) {
                result = obj_type->array.elem;
                if (obj_type->array.is_unordered)
                    report_unordered_position(ctx, idx_e->span);

                /* BOUNDS-03: Validate index expression is an integer type */
                if (idx_type && idx_type->kind != IRON_TYPE_ERROR &&
                    !iron_type_is_integer(idx_type)) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, idx_e->index->span,
                               "array index must be an integer type", NULL);
                }

                /* BOUNDS-01/02: Check constant index against known array size */
                long long idx_val;
                if (obj_type->array.size >= 0 &&
                    try_get_constant_int(idx_e->index, &idx_val)) {
                    if (idx_val < 0 || idx_val >= obj_type->array.size) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "index %lld is out of bounds for array of size %d",
                                 idx_val, obj_type->array.size);
                        emit_error(ctx, IRON_ERR_INDEX_OUT_OF_BOUNDS,
                                   idx_e->index->span, msg, NULL);
                    }
                }
            } else if (obj_type && obj_type->kind == IRON_TYPE_SIMD) {
                result = obj_type->simd.mask ? iron_type_make_primitive(IRON_TYPE_BOOL) : obj_type->simd.elem;
                if (!idx_type || !iron_type_is_integer(idx_type))
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, idx_e->index->span, "lane index must be an integer", NULL);
                long long i;
                if (try_get_constant_int(idx_e->index, &i) && (i < 0 || i >= obj_type->simd.lanes))
                    emit_error(ctx, IRON_ERR_INDEX_OUT_OF_BOUNDS, idx_e->index->span, "SIMD lane index outside vector", NULL);
            } else if (obj_type && obj_type->kind == IRON_TYPE_VIEW) {
                /* v[i]: element i of the view, bounds checked. */
                result = obj_type->view.elem;
                if (idx_type && idx_type->kind != IRON_TYPE_ERROR &&
                    !iron_type_is_integer(idx_type)) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, idx_e->index->span,
                               "view index must be an integer type", NULL);
                }
            } else if (obj_type && obj_type->kind == IRON_TYPE_STRING) {
                /* s[i]: the character at position i, as a String. */
                result = obj_type;
                if (idx_type && idx_type->kind != IRON_TYPE_ERROR &&
                    !iron_type_is_integer(idx_type)) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, idx_e->index->span,
                               "string index must be an integer type", NULL);
                }
            } else {
                /* Only lists, fixed arrays and strings are indexed. Any other
                 * value was typed as an error without a diagnostic, so
                 * `m[k] = v` on a Map reached the C compiler (#355). */
                if (obj_type && obj_type->kind != IRON_TYPE_ERROR) {
                    char hc = hash_container_kind(obj_type);
                    char msg[256];
                    snprintf(msg, sizeof(msg), "cannot index a value of type '%s'",
                             iron_type_to_string(obj_type, ctx->arena));
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, idx_e->span, msg,
                               hc == 'M' ? "a Map has no indexing: read with m.get(k) or m.get_or(k, d), write with m.put(k, v)"
                               : hc == 'S' ? "a Set has no indexing: test with s.has(v), insert with s.add(v)"
                               : "indexing takes a list, a fixed-size array or a String");
                }
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            idx_e->resolved_type = result;
            break;
        }

        case IRON_NODE_SLICE: {
            Iron_SliceExpr *se = (Iron_SliceExpr *)node;
            Iron_Type *obj_type = check_expr(ctx, se->object);
            Iron_Type *start_type = se->start ? check_expr(ctx, se->start) : NULL;
            Iron_Type *end_type   = se->end   ? check_expr(ctx, se->end)   : NULL;
            /* A slice is a new growable list of the elements in [start, end);
             * a string slice is a substring (code point positions). */
            result = iron_type_make_primitive(IRON_TYPE_ERROR);
            if (obj_type && obj_type->kind == IRON_TYPE_STRING) {
                result = obj_type;
            } else if (obj_type && obj_type->kind == IRON_TYPE_ARRAY && obj_type->array.elem &&
                !obj_type->array.is_bounded &&
                obj_type->array.elem->kind != IRON_TYPE_INTERFACE) {
                if (nocopy_element(obj_type->array.elem))
                    iron_report_nocopy(ctx->diags, ctx->arena, se->object, se->span, false,
                                       nocopy_element(obj_type->array.elem),
                                       "slicing", "read the selected indices in place, or slice a list of shared references");
                Iron_Type *lt = iron_type_make_array(ctx->arena, obj_type->array.elem, -1, false);
                if (lt) result = lt;
            } else if (obj_type && obj_type->kind != IRON_TYPE_ERROR) {
                char msg[256];
                snprintf(msg, sizeof(msg), "cannot slice a value of type '%s'",
                         iron_type_to_string(obj_type, ctx->arena));
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, se->span, msg,
                           "slicing takes a list or fixed-size array of non-interface elements");
            }
            se->resolved_type = result;

            /* SLICE-01: Validate start and end are integer types */
            if (start_type && start_type->kind != IRON_TYPE_ERROR &&
                !iron_type_is_integer(start_type)) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, se->start->span,
                           "slice start must be an integer type", NULL);
            }
            if (end_type && end_type->kind != IRON_TYPE_ERROR &&
                !iron_type_is_integer(end_type)) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, se->end->span,
                           "slice end must be an integer type", NULL);
            }

            /* SLICE-02/03/04: Check constant bounds */
            long long start_val, end_val;
            bool has_start = se->start && try_get_constant_int(se->start, &start_val);
            bool has_end   = se->end   && try_get_constant_int(se->end, &end_val);

            if (has_start && start_val < 0) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "slice start %lld is negative", start_val);
                emit_error(ctx, IRON_ERR_INVALID_SLICE_BOUNDS,
                           se->start->span, msg, NULL);
            } else if (has_start && has_end && start_val > end_val) {
                /* SLICE-02: start <= end */
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "slice start %lld is greater than end %lld",
                         start_val, end_val);
                emit_error(ctx, IRON_ERR_INVALID_SLICE_BOUNDS,
                           se->start->span, msg, NULL);
            }

            /* SLICE-03: end <= array size when all are constants */
            if (has_end && obj_type && obj_type->kind == IRON_TYPE_ARRAY &&
                obj_type->array.size >= 0) {
                if (end_val > obj_type->array.size) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "slice end %lld exceeds array size %d",
                             end_val, obj_type->array.size);
                    emit_error(ctx, IRON_ERR_INVALID_SLICE_BOUNDS,
                               se->end->span, msg, NULL);
                }
            }

            break;
        }

        case IRON_NODE_HEAP: {
            Iron_HeapExpr *he = (Iron_HeapExpr *)node;
            Iron_Node *saved_heap_operand = ctx->heap_operand;
            ctx->heap_operand = he->inner;
            result = check_expr(ctx, he->inner);
            ctx->heap_operand = saved_heap_operand;
            he->resolved_type = result;
            /* `heap` allocates an object or an array (manual 6.2). A
             * number or a Bool has no heap form: the binding was a heap
             * pointer the C used as the number. */
            if (result && (iron_type_is_numeric(result) || result->kind == IRON_TYPE_BOOL)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "'heap' cannot allocate a value of type '%s'",
                         iron_type_to_string(result, ctx->arena));
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, he->span, msg,
                           "heap takes an object construction, `heap T(args)`, or an "
                           "array, `heap [T; N]`; use Box[T] for a single value");
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                he->resolved_type = result;
                break;
            }
            /* Phase 22 READ-05: readonly method allocating heap memory.
             * Guard: Pitfall 1 — !ctx->in_pure_method prevents double-emit.
             * (Pure-tier heap-escape is a separate future check; readonly-tier
             * owns this diagnostic for non-pure readonly methods.) */
            if (ctx->in_readonly_method && !ctx->in_pure_method) {
                const char *type_nm = (result && result->kind == IRON_TYPE_OBJECT
                                       && result->object.decl
                                       && result->object.decl->name)
                                      ? result->object.decl->name : "T";
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "cannot allocate 'heap %s(...)' in readonly method",
                         type_nm);
                emit_error(ctx, IRON_ERR_READONLY_HEAP_ESCAPE, he->span, msg,
                           "a readonly method cannot allocate: drop `readonly` from it, or allocate in the caller");
            }
            /* Phase 28 ARENA-09 (Plan 28-03): arena-allocated type with a
             * transitive non-trivial destructor. Fires when this `heap` targets
             * an arena — either explicitly via `heap(in: arena) T(...)`
             * (he->arena_expr != NULL) or implicitly because the alloc sits
             * lexically inside an `in arena {}` block — and the allocated type
             * T transitively carries a user `drop` block. The arena bulk-frees
             * on reset()/restore() WITHOUT running per-object destructors, so
             * the drop silently never executes. `allow_drop_skip: true`
             * acknowledges this and suppresses the warning (W0605). */
            if (he->arena_expr) (void)check_expr(ctx, he->arena_expr);
            bool targets_arena = (he->arena_expr != NULL) ||
                                 (ctx->in_arena_block_depth > 0);
            if (targets_arena && !he->allow_drop_skip &&
                arena_type_has_nontrivial_dtor(result, ctx, 0)) {
                const char *type_nm = (result && result->kind == IRON_TYPE_OBJECT
                                       && result->object.decl
                                       && result->object.decl->name)
                                      ? result->object.decl->name : "T";
                char wmsg[256];
                snprintf(wmsg, sizeof(wmsg),
                         "arena-allocated %s has a non-trivial destructor "
                         "that will be skipped", type_nm);
                /* (a drop block, or a field that owns memory: a list, a
                 * string, a map, an rc handle, a closure) */
                emit_warning(ctx, IRON_WARN_ARENA_NONTRIVIAL_DTOR, he->span,
                             wmsg,
                             "the arena bulk-frees memory on reset() without "
                             "running drop; pass allow_drop_skip: true to "
                             "acknowledge, or allocate outside the arena");
            }
            break;
        }

        case IRON_NODE_RC: {
            Iron_RcExpr *re = (Iron_RcExpr *)node;
            Iron_Type *inner = check_expr(ctx, re->inner);
            /* `rc [..]` (#174): the list moves into a shared wrapper,
             * `__RcList[T](list)`; the next round sees the construction.
             * Not while T has an undecided part (`shared [weak null]`,
             * `shared [Mb.No]`, #1240): an `__RcList[weak Null]` instance
             * cannot be checked. The literal takes T from the expected type
             * once it is known (an annotation resolves a round later), and
             * an unannotated binding of it is E0229 (#1208). */
            if (inner && inner->kind == IRON_TYPE_ARRAY && inner->array.size < 0 &&
                !inner->array.is_bounded && inner->array.elem &&
                inner->array.elem->kind != IRON_TYPE_ERROR &&
                !type_has_hole(inner->array.elem)) {
                Iron_Type *rt = rc_list_type(ctx, inner->array.elem);
                if (rt->kind == IRON_TYPE_RC) {
                    Iron_ConstructExpr *ce = ARENA_ALLOC(ctx->arena, Iron_ConstructExpr);
                    Iron_Node **cargs = (Iron_Node **)iron_arena_arr_new(
                        ctx->arena, 1, sizeof(Iron_Node *));
                    if (!ce || !cargs) iron_oom_abort("typecheck.c:rc list wrap");
                    memset(ce, 0, sizeof(*ce));
                    cargs[0] = re->inner;
                    ce->span = re->span;
                    ce->kind = IRON_NODE_CONSTRUCT;
                    ce->type_name = rt->rc.inner->object.decl->name;
                    ce->args = cargs;
                    ce->arg_count = 1;
                    ce->resolved_type = rt->rc.inner;
                    re->list_literal = re->inner;
                    re->inner = (Iron_Node *)ce;
                }
                re->resolved_type = rt;
                result = rt;
                break;
            }
            /* A handle to an optional (`shared x`, x: S?) has no type a
             * program can write: `shared S?` is the optional handle,
             * (shared S)?, and the two were printed the same (#1306). */
            if (inner && inner->kind == IRON_TYPE_NULLABLE) {
                const char *it = iron_type_to_string(inner, ctx->arena);
                const char *bt = iron_type_to_string(inner->nullable.inner, ctx->arena);
                char msg[512], help[768];
                snprintf(msg, sizeof(msg),
                         "cannot share a value of optional type '%s': the result would be "
                         "'shared (%s)', a handle to the optional, not the optional "
                         "handle 'shared %s?'", it, it, bt);
                /* The rewrite, with the binding's own name where there is
                 * one; any other expression is bound first, since the test
                 * narrows a binding. */
                const char *nm = re->inner && re->inner->kind == IRON_NODE_IDENT
                    ? ((Iron_Ident *)re->inner)->name : NULL;
                if (nm)
                    snprintf(help, sizeof(help),
                             "test the value and share what it holds, "
                             "`if %s != null { shared %s }`; a 'shared %s?' is null or a "
                             "handle to a value of type '%s'", nm, nm, bt, bt);
                else
                    snprintf(help, sizeof(help),
                             "bind the value, test it and share what it holds, "
                             "`val x = ...` then `if x != null { shared x }`; a 'shared %s?' "
                             "is null or a handle to a value of type '%s'", bt, bt);
                emit_error(ctx, IRON_ERR_SHARED_OF_OPTIONAL, re->span, msg, help);
                result = re->resolved_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            result = inner ? iron_type_make_rc(ctx->arena, inner)
                           : iron_type_make_primitive(IRON_TYPE_ERROR);
            re->resolved_type = result;
            /* Phase 28 ARENA-08 (Plan 28-03): `rc T(...)` allocation inside a
             * lexical `in arena {}` block is forbidden — the closed-policy
             * lattice {stack, heap, rc, weak rc, arena} rejects refcounted
             * policies inside an arena (rc drop discipline conflicts with the
             * arena's batch mass-invalidation on reset). Message contains the
             * substring `arena` per rc_in_arena.expected. */
            if (ctx->in_arena_block_depth > 0) {
                emit_error(ctx, IRON_ERR_RC_IN_ARENA, re->span,
                           "shared cannot be allocated in an arena",
                           "shared lifecycle is incompatible with arena reset "
                           "semantics; allocate the shared value outside the "
                           "`in arena {}` block, or use a non-shared allocation "
                           "(stack or heap) inside the arena");
            }
            /* Phase 26 READ-05 extension (Plan 26-02): `rc T(...)` in
             * readonly method is forbidden — mirrors the Phase 22 IRON_NODE_
             * HEAP arm above (lines ~3957-3978). The Phase 22 §6 hint already
             * names both `heap T(...)` AND `rc T(...)` anticipating this
             * Phase 26 extension. */
            if (ctx->in_readonly_method && !ctx->in_pure_method) {
                const char *type_nm = (inner && inner->kind == IRON_TYPE_OBJECT
                                       && inner->object.decl
                                       && inner->object.decl->name)
                                      ? inner->object.decl->name : "T";
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "cannot allocate 'shared %s(...)' in readonly method",
                         type_nm);
                emit_error(ctx, IRON_ERR_READONLY_HEAP_ESCAPE, re->span, msg,
                           "a readonly method cannot allocate: drop `readonly` from it, or allocate in the caller");
            }
            break;
        }

        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *ce = (Iron_ComptimeExpr *)node;
            result = check_expr(ctx, ce->inner);
            ce->resolved_type = result;
            break;
        }

        /* Phase 27 POL-08 (Plan 27-02): `weak rc null` constructor expression.
         * Resolves to IRON_TYPE_WEAK_RC of an unresolved inner type — the
         * variable-annotation context coerces the inner via types_assignable
         * (when the LHS annotation has kind IRON_TYPE_WEAK_RC). When no
         * context-typing is available, the expression typechecks but produces
         * a weak rc of NULL inner — emit_c renders it as a literal NULL. */
        case IRON_NODE_WEAK_RC_NULL: {
            Iron_WeakRcNullExpr *wn = (Iron_WeakRcNullExpr *)node;
            /* Phase 28 ARENA-08 (Plan 28-03): the `weak rc <expr>` allocation
             * form (is_alloc_form) is parser-deferred. Decide here:
             *   - inside `in arena {}` (depth>0) → E0301 (weak rc in arena);
             *   - outside an arena → E0298 (closed-policy: bare weak-rc alloc
             *     is invalid; use `<rc>.downgrade()` or `weak rc null`). This
             *     preserves the pre-Phase-28 rejection the parser used to emit
             *     directly for `weak rc T(...)`. */
            if (wn->is_alloc_form) {
                if (wn->alloc_inner) (void)check_expr(ctx, wn->alloc_inner);
                if (ctx->in_arena_block_depth > 0) {
                    emit_error(ctx, IRON_ERR_RC_IN_ARENA, wn->span,
                               "weak cannot be allocated in an arena",
                               "weak lifecycle is incompatible with arena "
                               "reset/batch-invalidation; allocate the value "
                               "outside the `in arena {}` block");
                } else {
                    emit_error(ctx, IRON_ERR_CLOSED_POLICY_KEYWORD, wn->span,
                               "weak allocation form is invalid; use "
                               "`weak null` or `<shared_value>.weak()` "
                               "to construct a weak reference",
                               "the lifecycle policy closed set is "
                               "{stack, heap, shared, weak}; weak values are "
                               "constructed via `weak null` or "
                               "`<shared_value>.weak()`");
                }
            }
            /* Use IRON_TYPE_NULL as the inner sentinel — the assignment site
             * will rewrite resolved_type when binding to a `weak rc T` LHS. */
            Iron_Type *null_inner = iron_type_make_primitive(IRON_TYPE_NULL);
            result = iron_type_make_weak_rc(ctx->arena, null_inner);
            if (!result) result = iron_type_make_primitive(IRON_TYPE_ERROR);
            wn->resolved_type = result;
            break;
        }

        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)node;
            /* The function type expected here, if the lambda is a call
             * argument or initializes an annotated binding. Consume it so it
             * does not leak into lambdas nested in this one. */
            Iron_Type *expected_fn = ctx->lambda_expected_type;
            ctx->lambda_expected_type = NULL;
            if (expected_fn && (expected_fn->kind != IRON_TYPE_FUNC ||
                                expected_fn->func.param_count != le->param_count))
                expected_fn = NULL;
            /* Build the FUNC type for the lambda so it is callable.
             * Param types come from annotations, or from the expected
             * function type for unannotated params. */
            Iron_Type **param_types = NULL;
            if (le->param_count > 0) {
                param_types = (Iron_Type **)iron_arena_alloc(
                    ctx->arena,
                    (size_t)le->param_count * sizeof(Iron_Type *),
                    _Alignof(Iron_Type *));
                if (!param_types) { /* HARD-09 REPLACE (typecheck.c:check_expr LAMBDA param_types) */ return false; }
                for (int p = 0; p < le->param_count; p++) {
                    Iron_Param *ap = (Iron_Param *)le->params[p];
                    /* A lambda is only ever a function value, and a function
                     * value takes its arguments by value (#1541). The `var`
                     * was accepted and let the body push to, write through
                     * and pass on a list the caller still owned. */
                    ap->of_lambda = true;
                    if (ap->is_var) {
                        char vmsg[256];
                        snprintf(vmsg, sizeof(vmsg),
                                 "lambda parameter '%s' cannot be `var`",
                                 ap->name ? ap->name : "?");
                        emit_error(ctx, IRON_ERR_VAR_PARAM_FUNC_VALUE, ap->span, vmsg,
                                   "a function value takes its arguments by value and cannot change "
                                   "the caller's: remove `var`");
                    }
                    if (ap->type_ann) {
                        param_types[p] = resolve_type_annotation(ctx, ap->type_ann);
                    } else if (expected_fn && expected_fn->func.param_types[p]) {
                        param_types[p] = expected_fn->func.param_types[p];
                    } else {
                        /* Used to become Void silently, which surfaced as
                         * confusing mismatches at every use of the param. */
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot infer the type of lambda parameter '%s'",
                                 ap->name ? ap->name : "?");
                        emit_error(ctx, IRON_ERR_LAMBDA_PARAM_TYPE, ap->span, msg,
                                   "annotate it, e.g. func(x: Int), or pass the "
                                   "lambda where a function type is expected");
                        param_types[p] = iron_type_make_primitive(IRON_TYPE_ERROR);
                    }
                    ap->resolved_type = param_types[p];
                }
            }
            Iron_Type *ret_t = NULL;
            if (le->return_type) {
                ret_t = resolve_type_annotation(ctx, le->return_type);
            } else if (expected_fn) {
                /* func(e) { e > 3 } passed as func(Int) -> Bool returns Bool. */
                ret_t = expected_fn->func.return_type;
            }
            if (ret_t && ret_t->kind == IRON_TYPE_VOID) ret_t = NULL;
            /* A single-expression body is its return value when the lambda
             * returns something: func(x: Int) -> Int { x * 2 }. It used to
             * pass the checker and fail in lowering with an internal
             * return-type error. */
            if (ret_t && le->body && le->body->kind == IRON_NODE_BLOCK) {
                Iron_Block *lb = (Iron_Block *)le->body;
                if (lb->stmt_count == 1 && lb->stmts[0] &&
                    node_is_value_expression(lb->stmts[0])) {
                    Iron_ReturnStmt *rs = iron_arena_alloc(
                        ctx->arena, sizeof(Iron_ReturnStmt), _Alignof(Iron_ReturnStmt));
                    if (rs) {
                        memset(rs, 0, sizeof(*rs));
                        rs->kind  = IRON_NODE_RETURN;
                        rs->span  = lb->stmts[0]->span;
                        rs->value = lb->stmts[0];
                        lb->stmts[0] = (Iron_Node *)rs;
                    }
                }
            }
            /* Push a function scope and declare lambda params so the body
             * can type-check variable references correctly. */
            Iron_Type *prev_ret = ctx->current_return_type;
            bool prev_try_lambda = ctx->try_in_lambda;
            Iron_Type *prev_try_outer = ctx->try_outer_return;
            if (!ctx->try_in_lambda) ctx->try_outer_return = prev_ret;
            ctx->try_in_lambda = true;
            ctx->current_return_type = ret_t;
            tc_push_scope(ctx, IRON_SCOPE_FUNCTION);
            for (int p = 0; p < le->param_count; p++) {
                Iron_Param *ap = (Iron_Param *)le->params[p];
                tc_define(ctx, ap->name, IRON_SYM_PARAM, (Iron_Node *)le->params[p],
                          ap->span, false, param_types ? param_types[p] : NULL);
            }
            {
                int saved_depth = ctx->loop_depth;
                int saved_defer = ctx->defer_depth;
                ReturnTarget saved_return_target = ctx->return_target;
                /* A return in the lambda returns from the lambda, not from
                 * the init or drop body it is written in (E0250 / E0252 /
                 * E0288 were reported for `self.f = func() { return 0 }`). */
                bool saved_init = ctx->in_init_method;
                bool saved_drop = ctx->in_drop_method;
                ctx->loop_depth = 0;
                ctx->defer_depth = 0;
                ctx->return_target = RETURN_TO_FUNCTION;
                ctx->in_init_method = false;
                ctx->in_drop_method = false;
                int saved_iterables = ctx->iterable_count;
                ctx->iterable_count = 0;
                unsigned saved_target = ctx->target_features;
                ctx->target_features = 0;
                if (le->body) check_stmt(ctx, le->body);
                ctx->target_features = saved_target;
                ctx->iterable_count = saved_iterables;
                ctx->loop_depth = saved_depth;
                ctx->defer_depth = saved_defer;
                ctx->return_target = saved_return_target;
                ctx->in_init_method = saved_init;
                ctx->in_drop_method = saved_drop;
            }
            check_missing_return_body(ctx, ret_t, le->body, NULL);
            tc_pop_scope(ctx);
            ctx->current_return_type = prev_ret;
            ctx->try_in_lambda = prev_try_lambda;
            ctx->try_outer_return = prev_try_outer;
            result = iron_type_make_func(ctx->arena, param_types, le->param_count, ret_t);
            le->resolved_type = result;
            break;
        }

        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)node;
            Iron_Type *ht = check_expr(ctx, ae->handle);
            if (is_task_handle(ht)) iron_report_lent_use(ctx->arena, ctx->diags, ae->handle, "await", "consume");
            if (!is_task_handle(ht) && ht && ht->kind != IRON_TYPE_ERROR) {
                char msg[256];
                snprintf(msg, sizeof(msg), "'await' takes a spawn handle, got '%s'",
                         iron_type_to_string(ht, ctx->arena));
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, ae->span, msg,
                           "await a Task[T] value");
            }
            result = is_task_handle(ht) && ht->object.elem ? ht->object.elem
                       : iron_type_make_primitive(IRON_TYPE_ERROR);
            ae->resolved_type = result;
            break;
        }

        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)node;
            /* Phase 59 01d: tuple literal — parser emits these as ARRAY_LIT
             * with a type_ann sentinel (Iron_TypeAnnotation with is_tuple=true).
             * Heterogeneous-retained: we preserve every element type in a
             * fresh IRON_TYPE_TUPLE instead of collapsing to a common type. */
            if (al->type_ann && al->type_ann->kind == IRON_NODE_TYPE_ANNOTATION) {
                Iron_TypeAnnotation *tag = (Iron_TypeAnnotation *)al->type_ann;
                if (tag->is_tuple) {
                    int n = al->element_count;
                    Iron_Type **tup_elems = (Iron_Type **)iron_arena_alloc(
                        ctx->arena, sizeof(Iron_Type *) * (size_t)n,
                        _Alignof(Iron_Type *));
                    if (!tup_elems) { /* HARD-09 REPLACE (typecheck.c:check_expr ARRAY_LIT tuple) */ return false; }
                    /* An expected tuple type (a return, an annotation) gives
                     * each element its expected type (#626). */
                    Iron_Type *tex = al->context_type && al->context_type->kind == IRON_TYPE_TUPLE &&
                                     al->context_type->tuple.elem_count == n
                                     ? al->context_type : NULL;
                    for (int i = 0; i < n; i++) {
                        Iron_Type *et = tex
                            ? check_expected(ctx, &al->elements[i], tex->tuple.elem_types[i], "the element", false)
                            : check_expr(ctx, al->elements[i]);
                        if (!et) et = iron_type_make_primitive(IRON_TYPE_ERROR);
                        tup_elems[i] = et;
                    }
                    result = iron_type_make_tuple(ctx->arena, tup_elems, n);
                    al->resolved_type = result;
                    break;
                }
            }
            if (al->context_type) {
                for (int i = 0; i < al->element_count; i++)
                    check_expected(ctx, &al->elements[i], al->context_type->array.elem, "the element", false);
                result = al->context_type;
                al->resolved_type = result;
                break;
            }
            if (al->size) check_expr(ctx, al->size);
            Iron_Type *elem_type = NULL;
            Iron_Type **elem_types = NULL; /* track all element types for mixed-type detection */
            /* [Type; Size] form: resolve element type from the annotation so
             * the empty-literal E0229 path below does not mis-fire on
             * sized-array syntax (e.g. `heap [UInt8; 100]`). */
            if (al->type_ann && al->element_count == 0) {
                elem_type = resolve_type_annotation(ctx, al->type_ann);
                /* `val xs = [Int; 3]` built an empty growable list: the
                 * size was dropped. `[T; N]` is a type (manual 2.3); only
                 * `heap [T; N]` allocates a buffer of that size. */
                if (al->size && elem_type && elem_type->kind != IRON_TYPE_ERROR &&
                    node != ctx->heap_operand) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, al->span,
                               "'[T; N]' is a type, not a value",
                               "write the elements: `val xs: [Int; 3] = [0, 0, 0]`, "
                               "or `fill(3, 0)` for a list of 3 zeros");
                    elem_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                }
            }
            bool lit_has_null = false;
            Iron_Type **own_ts = al->element_count > 0
                ? iron_arena_alloc(ctx->arena, sizeof(Iron_Type *) * (size_t)al->element_count,
                                   _Alignof(Iron_Type *))
                : NULL;
            for (int i = 0; i < al->element_count; i++) {
                Iron_Type *et = check_expr(ctx, al->elements[i]);
                if (own_ts) own_ts[i] = et;
                if (et && et->kind == IRON_TYPE_NULL) { lit_has_null = true; continue; }
                if (!elem_type && et) elem_type = et;
                if (et) arrput(elem_types, et);
            }
            /* `[Mb.No, Mb.So(1)]`, `[weak null, p.weak()]`: an element that
             * has no type of its own takes the type of the first element
             * that has one (#1208), instead of the list taking the open
             * type of its first element. */
            if (elem_type) {
                Iron_Type *full = type_has_hole(elem_type) ? NULL : elem_type;
                for (int i = 0; i < arrlen(elem_types) && !full; i++) {
                    Iron_Type *et = elem_types[i];
                    if (et->kind == elem_type->kind && !type_has_hole(et) &&
                        (et->kind != IRON_TYPE_ENUM || et->enu.decl == elem_type->enu.decl))
                        full = et;
                }
                if (full) {
                    for (int i = 0; i < al->element_count; i++) {
                        Iron_Type *et = own_ts ? own_ts[i] : NULL;
                        if (et && et->kind == full->kind && type_has_hole(et) &&
                            (et->kind != IRON_TYPE_ENUM || et->enu.decl == full->enu.decl))
                            check_expected(ctx, &al->elements[i], full, "the element", false);
                    }
                    for (int i = 0; i < arrlen(elem_types); i++)
                        if (elem_types[i]->kind == full->kind && type_has_hole(elem_types[i]))
                            elem_types[i] = full;
                    elem_type = full;
                }
            }
            /* `[1, null, 3]`: null elements make the literal a `[T?]`. */
            if (lit_has_null && elem_type && elem_type->kind != IRON_TYPE_ERROR &&
                elem_type->kind != IRON_TYPE_NULLABLE) {
                Iron_Type *nt = iron_type_make_nullable(ctx->arena, elem_type);
                if (nt) elem_type = nt;
            }
            /* Check for mixed-type array: if elements have different object types
             * that all implement a common interface, infer the interface as elem_type */
            if (elem_type && elem_type->kind == IRON_TYPE_OBJECT &&
                arrlen(elem_types) > 1) {
                bool has_different_types = false;
                for (int i = 1; i < arrlen(elem_types); i++) {
                    if (elem_types[i] != elem_type &&
                        !(elem_types[i]->kind == IRON_TYPE_OBJECT &&
                          elem_types[i]->object.decl == elem_type->object.decl)) {
                        has_different_types = true;
                        break;
                    }
                }
                if (has_different_types) {
                    /* Find common interface: check first element's implements list */
                    Iron_ObjectDecl *first_obj = elem_type->object.decl;
                    if (first_obj) {
                        for (int ii = 0; ii < first_obj->implements_count; ii++) {
                            const char *iface_name = first_obj->implements_names[ii];
                            bool all_implement = true;
                            for (int ei = 1; ei < arrlen(elem_types); ei++) {
                                Iron_Type *et2 = elem_types[ei];
                                if (!et2 || et2->kind != IRON_TYPE_OBJECT || !et2->object.decl) {
                                    all_implement = false; break;
                                }
                                Iron_ObjectDecl *od2 = et2->object.decl;
                                bool found = false;
                                for (int ji = 0; ji < od2->implements_count; ji++) {
                                    if (strcmp(od2->implements_names[ji], iface_name) == 0) {
                                        found = true; break;
                                    }
                                }
                                if (!found) { all_implement = false; break; }
                            }
                            if (all_implement) {
                                /* Found common interface — use it as elem type */
                                Iron_Symbol *isym = iron_scope_lookup(ctx->global_scope, iface_name);
                                if (isym && isym->type && isym->type->kind == IRON_TYPE_INTERFACE) {
                                    elem_type = isym->type;
                                }
                                break;
                            }
                        }
                    }
                }
            }
            /* Elements of different kinds (`[n, "x"]`): the list has one
             * element type. The C stored the String into an int64_t list
             * (the literal was accepted, then failed in the C compiler). */
            if (elem_type && elem_type->kind != IRON_TYPE_ERROR &&
                elem_type->kind != IRON_TYPE_INTERFACE) {
                Iron_Type *base_t = elem_type->kind == IRON_TYPE_NULLABLE
                    ? elem_type->nullable.inner : elem_type;
                for (int i = 0; base_t && i < arrlen(elem_types); i++) {
                    Iron_Type *et = elem_types[i];
                    if (!et || et->kind == IRON_TYPE_ERROR) continue;
                    if (et->kind == IRON_TYPE_NULLABLE && et->nullable.inner) et = et->nullable.inner;
                    if (et->kind == base_t->kind) continue;
                    if (iron_type_is_numeric(et) && iron_type_is_numeric(base_t)) continue;
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "list literal elements have different types: '%s' and '%s'",
                             iron_type_to_string(base_t, ctx->arena),
                             iron_type_to_string(et, ctx->arena));
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, al->span, msg,
                               "a list holds elements of one type");
                    elem_type = iron_type_make_primitive(IRON_TYPE_ERROR);
                    break;
                }
            }
            arrfree(elem_types);
            if (!elem_type) {
                /* Empty literal with no expected-type context: emit a
                 * targeted diagnostic instead of silently producing
                 * [<error>] which causes a misleading downstream
                 * type-mismatch. Callers with an expected type should
                 * use check_expr_with_expected, which short-circuits
                 * this path entirely. */
                if (al->element_count == 0) {
                    emit_error(ctx, IRON_ERR_EMPTY_LITERAL_NO_TYPE, al->span,
                               "cannot infer element type of empty array literal; "
                               "add a type annotation like `var x: [T] = []`",
                               NULL);
                } else if (lit_has_null) {
                    emit_error(ctx, IRON_ERR_EMPTY_LITERAL_NO_TYPE, al->span,
                               "cannot infer element type of a list literal of nulls; "
                               "add a type annotation like `var x: [T?] = [null]`",
                               NULL);
                }
                elem_type = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            if (type_is_tuple_elem(elem_type)) {
                report_tuple_list(ctx, al->span);
                elem_type = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            result = iron_type_make_array(ctx->arena, elem_type, -1, false);
            al->resolved_type = result;
            break;
        }

        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
            /* Look up enum type in global scope */
            Iron_Symbol *esym = iron_scope_lookup(ctx->global_scope, ec->enum_name);
            if (!esym || !esym->type || esym->type->kind != IRON_TYPE_ENUM) {
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            Iron_Type *enum_type = esym->type;
            Iron_EnumDecl *ed = enum_type->enu.decl;
            report_private_enum(ctx, ed, ec->span);

            /* Generic enum: infer type args from argument types */
            if (ed->generic_param_count > 0) {
                int vi = find_variant_index(ed, ec->variant_name);
                if (vi < 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "enum '%s' has no variant '%s'",
                             ec->enum_name, ec->variant_name);
                    emit_error(ctx, IRON_ERR_UNKNOWN_VARIANT, ec->span, msg, iron_enum_variant_help(ctx->arena, ed, ec->variant_name));
                    result = iron_type_make_primitive(IRON_TYPE_ERROR);
                    break;
                }
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];
                /* `Res.Ok()` for a Res[Void, E]: the variant whose whole
                 * payload is a type parameter, built with no argument,
                 * makes that parameter Void. Not where a Res[Int, E] is
                 * expected: there the argument is missing. */
                int void_param = -1;
                if (ec->arg_count == 0 && ev->payload_count == 1) {
                    void_param = enum_param_named(ed, ev->payload_type_anns[0]);
                    Iron_Type *xi = ctx->enum_construct_expected;
                    if (void_param >= 0 && xi && xi->kind == IRON_TYPE_ENUM &&
                        xi->enu.decl == ed && xi->enu.type_args &&
                        xi->enu.type_arg_count == ed->generic_param_count &&
                        xi->enu.type_args[void_param] &&
                        xi->enu.type_args[void_param]->kind != IRON_TYPE_VOID &&
                        xi->enu.type_args[void_param]->kind != IRON_TYPE_NULL &&
                        xi->enu.type_args[void_param]->kind != IRON_TYPE_GENERIC_PARAM)
                        void_param = -1;
                }
                if (ec->arg_count != ev->payload_count && void_param < 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "%s.%s expects %d argument(s) but got %d",
                             ec->enum_name, ec->variant_name, ev->payload_count, ec->arg_count);
                    emit_error(ctx, IRON_ERR_PATTERN_ARITY, ec->span, msg, NULL);
                    ec->resolved_type = enum_type;
                    result = enum_type;
                    break;
                }

                /* Infer type args from argument types */
                Iron_Type **inferred_args = iron_arena_alloc(ctx->arena,
                    sizeof(Iron_Type *) * (size_t)ed->generic_param_count,
                    _Alignof(Iron_Type *));
                if (!inferred_args) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT inferred_args) */ return false; }
                memset(inferred_args, 0,
                    sizeof(Iron_Type *) * (size_t)ed->generic_param_count);

                /* Push generic param scope for resolving payload type annotations */
                Iron_Scope *saved_gen = ctx->global_scope;
                Iron_Scope *gen_scope = iron_scope_create(ctx->arena,
                    ctx->global_scope, IRON_SCOPE_BLOCK);
                for (int gi = 0; gi < ed->generic_param_count; gi++) {
                    /* PROT-03 row 16 (AUDIT-01 M-severity): assert kind on
                     * ed->generic_params[gi] before the Iron_Ident cast. */
                    if (ed->generic_params[gi])
                        IRON_NODE_ASSERT_KIND(ed->generic_params[gi], IRON_NODE_IDENT);
                    Iron_Ident *param = (Iron_Ident *)ed->generic_params[gi];
                    if (param) {
                        Iron_Type *gpt = iron_type_make_generic_param(
                            ctx->arena, param->name, NULL);
                        Iron_Symbol *gsym = iron_symbol_create(ctx->arena,
                            param->name, IRON_SYM_TYPE, NULL,
                            (Iron_Span){0, 0, 0, 0, 0});
                        gsym->type = gpt;
                        iron_scope_define(gen_scope, ctx->arena, gsym);
                    }
                }
                ctx->global_scope = gen_scope;

                Iron_Type *exp_inst = ctx->enum_construct_expected;
                ctx->enum_construct_expected = NULL;
                bool use_exp = exp_inst && exp_inst->kind == IRON_TYPE_ENUM &&
                    exp_inst->enu.decl == ed && exp_inst->enu.type_args &&
                    exp_inst->enu.type_arg_count == ed->generic_param_count &&
                    exp_inst->enu.variant_payload_types &&
                    exp_inst->enu.variant_payload_types[vi];
                bool exp_fits = use_exp;
                /* Type-check args and infer generic type params */
                for (int j = 0; j < ec->arg_count; j++) {
                    Iron_Type *ept = use_exp ? exp_inst->enu.variant_payload_types[vi][j] : NULL;
                    Iron_Type *arg_t = ept ? check_expected(ctx, &ec->args[j], ept, "the element", false)
                                           : check_expr(ctx, ec->args[j]);
                    if (use_exp && (!ept || !arg_t || arg_t->kind == IRON_TYPE_ERROR ||
                                    !types_assignable(ept, arg_t)))
                        exp_fits = false;
                    Iron_Type *expected = resolve_type_annotation(
                        ctx, ev->payload_type_anns[j]);
                    /* If expected is GENERIC_PARAM, map it to arg_t */
                    if (expected && expected->kind == IRON_TYPE_GENERIC_PARAM) {
                        for (int gi = 0; gi < ed->generic_param_count; gi++) {
                            /* PROT-03 row 17 (AUDIT-01 M-severity): assert kind
                             * on ed->generic_params[gi] before the Iron_Ident cast. */
                            if (ed->generic_params[gi])
                                IRON_NODE_ASSERT_KIND(ed->generic_params[gi], IRON_NODE_IDENT);
                            Iron_Ident *param = (Iron_Ident *)ed->generic_params[gi];
                            if (param && expected->generic_param.name &&
                                strcmp(param->name, expected->generic_param.name) == 0) {
                                inferred_args[gi] = arg_t;
                                break;
                            }
                        }
                    }
                    /* If expected is a generic enum like Tree[T] and arg_t is the
                     * same enum with concrete type args like Tree[Int], infer T=Int.
                     * This handles recursive generic variants: Branch(Tree[T], Tree[T]). */
                    if (expected && expected->kind == IRON_TYPE_ENUM &&
                        arg_t && arg_t->kind == IRON_TYPE_ENUM &&
                        expected->enu.decl && expected->enu.decl == arg_t->enu.decl &&
                        expected->enu.type_arg_count > 0 &&
                        expected->enu.type_arg_count == arg_t->enu.type_arg_count) {
                        for (int ta = 0; ta < expected->enu.type_arg_count; ta++) {
                            Iron_Type *exp_ta = expected->enu.type_args
                                               ? expected->enu.type_args[ta] : NULL;
                            Iron_Type *arg_ta = arg_t->enu.type_args
                                               ? arg_t->enu.type_args[ta] : NULL;
                            if (exp_ta && exp_ta->kind == IRON_TYPE_GENERIC_PARAM && arg_ta) {
                                for (int gi = 0; gi < ed->generic_param_count; gi++) {
                                    /* PROT-03 row 18 (AUDIT-01 M-severity): assert kind
                                     * on ed->generic_params[gi] before the Iron_Ident cast. */
                                    if (ed->generic_params[gi])
                                        IRON_NODE_ASSERT_KIND(ed->generic_params[gi], IRON_NODE_IDENT);
                                    Iron_Ident *param = (Iron_Ident *)ed->generic_params[gi];
                                    if (param && exp_ta->generic_param.name &&
                                        strcmp(param->name, exp_ta->generic_param.name) == 0) {
                                        inferred_args[gi] = arg_ta;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                ctx->global_scope = saved_gen;
                /* Every argument fits the expected instance's payload: it is
                 * that instance (`Mb.So(null)` where an Mb[Int?] is expected,
                 * not an Mb[Null]). */
                if (exp_fits)
                    for (int gi = 0; gi < ed->generic_param_count; gi++)
                        inferred_args[gi] = exp_inst->enu.type_args[gi];
                if (void_param >= 0)
                    inferred_args[void_param] = iron_type_make_primitive(IRON_TYPE_VOID);
                {
                    bool bad_void = false;
                    for (int gi = 0; gi < ed->generic_param_count; gi++)
                        if (inferred_args[gi] && inferred_args[gi]->kind == IRON_TYPE_VOID &&
                            !enum_param_may_be_void(ed, gi))
                            bad_void = true;
                    if (bad_void) {
                        report_void(ctx, ec->span, VOID_HELP_ENUM);
                        ec->resolved_type = NULL;
                        result = iron_type_make_primitive(IRON_TYPE_ERROR);
                        break;
                    }
                }

                check_generic_constraints(ctx, ed->generic_params, ed->generic_param_count,
                                          inferred_args, ed->generic_param_count, ec->span);

                /* Build mangled name from inferred args.
                 * Use type_mangle_component to ensure C-identifier-safe names
                 * for nested generic types (e.g. Option[Int] -> "Option_Int"). */
                Iron_StrBuf sb = iron_strbuf_create(64);
                iron_strbuf_appendf(&sb, "Iron_%s", ed->name);
                for (int gi = 0; gi < ed->generic_param_count; gi++) {
                    if (inferred_args[gi]) {
                        iron_strbuf_appendf(&sb, "_%s",
                            type_mangle_component(inferred_args[gi], ctx->arena));
                    } else {
                        iron_strbuf_appendf(&sb, "_unknown");
                    }
                }
                const char *mangled = iron_arena_strdup(ctx->arena,
                    iron_strbuf_get(&sb), sb.len);
                if (!mangled) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT mangled) */ return false; }
                iron_strbuf_free(&sb);

                /* Check mono_registry: if this mangled type was already built
                 * (e.g. from the function signature resolution), reuse it to
                 * ensure payload_is_boxed is correctly populated. */
                {
                    ptrdiff_t reg2_idx = shgeti(ctx->mono_registry, mangled);
                    if (reg2_idx >= 0) {
                        ec->resolved_type = ctx->mono_registry[reg2_idx].value;
                        result = ec->resolved_type;
                        break;
                    }
                }

                /* Create monomorphized type */
                Iron_Type *mono = iron_arena_alloc(ctx->arena, sizeof(Iron_Type),
                    _Alignof(Iron_Type));
                if (!mono) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT mono) */ return false; }
                memset(mono, 0, sizeof(*mono));
                mono->kind = IRON_TYPE_ENUM;
                mono->enu.decl = ed;
                mono->enu.type_args = inferred_args;
                mono->enu.type_arg_count = ed->generic_param_count;
                mono->enu.mangled_name = mangled;

                /* Register in mono_registry before payload resolution (cycle detection). */
                const char *mono2_key = iron_arena_strdup(ctx->arena, mangled, strlen(mangled));
                if (!mono2_key) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT mono2_key) */ return false; }
                shput(ctx->mono_registry, mono2_key, mono);

                /* Substitute variant_payload_types:
                 * Bind concrete inferred_args in gen_scope (not GENERIC_PARAMs)
                 * so recursive payload resolution sees Tree[Int] not Tree[T]. */
                Iron_Type ***vpt = iron_arena_alloc(ctx->arena,
                    sizeof(Iron_Type **) * (size_t)ed->variant_count,
                    _Alignof(Iron_Type **));
                if (!vpt) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT vpt) */ return false; }
                memset(vpt, 0, sizeof(Iron_Type **) * (size_t)ed->variant_count);
                Iron_Scope *saved_gen2 = ctx->global_scope;
                Iron_Scope *gen2 = iron_scope_create(ctx->arena,
                    ctx->global_scope, IRON_SCOPE_BLOCK);
                for (int gi = 0; gi < ed->generic_param_count; gi++) {
                    /* PROT-03 unenumerated bonus (AUDIT-01 M-severity sibling
                     * of rows 16-18): assert kind on ed->generic_params[gi]
                     * before the Iron_Ident cast at the second gen-scope build
                     * for variant payload type substitution. */
                    if (ed->generic_params[gi])
                        IRON_NODE_ASSERT_KIND(ed->generic_params[gi], IRON_NODE_IDENT);
                    Iron_Ident *param = (Iron_Ident *)ed->generic_params[gi];
                    if (param) {
                        Iron_Symbol *gsym = iron_symbol_create(ctx->arena,
                            param->name, IRON_SYM_TYPE, NULL,
                            (Iron_Span){0, 0, 0, 0, 0});
                        gsym->type = (gi < ed->generic_param_count && inferred_args[gi])
                                     ? inferred_args[gi]
                                     : iron_type_make_generic_param(
                                           ctx->arena, param->name, NULL);
                        iron_scope_define(gen2, ctx->arena, gsym);
                    }
                }
                ctx->global_scope = gen2;
                for (int vj = 0; vj < ed->variant_count; vj++) {
                    Iron_EnumVariant *vev = (Iron_EnumVariant *)ed->variants[vj];
                    if (vev->payload_count == 0) { vpt[vj] = NULL; continue; }
                    Iron_Type **row = iron_arena_alloc(ctx->arena,
                        sizeof(Iron_Type *) * (size_t)vev->payload_count,
                        _Alignof(Iron_Type *));
                    if (!row) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT vpt row) */ return false; }
                    for (int kk = 0; kk < vev->payload_count; kk++) {
                        /* T is bound to concrete inferred_args[i] in gen2 scope,
                         * so no post-substitution needed. */
                        row[kk] = resolve_type_annotation(ctx, vev->payload_type_anns[kk]);
                    }
                    vpt[vj] = row;
                }
                ctx->global_scope = saved_gen2;
                mono->enu.variant_payload_types = vpt;

                /* Compute payload_is_boxed for monomorphized type (path 2) */
                bool **pib2 = iron_arena_alloc(ctx->arena,
                    sizeof(bool *) * (size_t)ed->variant_count, _Alignof(bool *));
                if (!pib2) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT pib2) */ return false; }
                memset(pib2, 0, sizeof(bool *) * (size_t)ed->variant_count);
                for (int vj2 = 0; vj2 < ed->variant_count; vj2++) {
                    Iron_EnumVariant *vev2 = (Iron_EnumVariant *)ed->variants[vj2];
                    if (vev2->payload_count == 0) continue;
                    bool *pib2_row = iron_arena_alloc(ctx->arena,
                        sizeof(bool) * (size_t)vev2->payload_count, _Alignof(bool));
                    if (!pib2_row) { /* HARD-09 REPLACE (typecheck.c:check_expr ENUM_CONSTRUCT pib2 row) */ return false; }
                    memset(pib2_row, 0, sizeof(bool) * (size_t)vev2->payload_count);
                    for (int kk2 = 0; kk2 < vev2->payload_count; kk2++) {
                        if (vpt[vj2] && vpt[vj2][kk2]) {
                            pib2_row[kk2] = iron_type_equals(vpt[vj2][kk2], mono);
                        }
                    }
                    pib2[vj2] = pib2_row;
                }
                mono->enu.payload_is_boxed = pib2;

                ec->resolved_type = mono;
                result = mono;
                break;
            }

            /* Non-generic enum: standard handling */
            int vi = find_variant_index(ed, ec->variant_name);
            if (vi < 0) {
                char msg[256];
                snprintf(msg, sizeof(msg), "enum '%s' has no variant '%s'",
                         ec->enum_name, ec->variant_name);
                emit_error(ctx, IRON_ERR_UNKNOWN_VARIANT, ec->span, msg, iron_enum_variant_help(ctx->arena, ed, ec->variant_name));
                result = iron_type_make_primitive(IRON_TYPE_ERROR);
                break;
            }
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];
            /* Check argument count matches payload count */
            if (ec->arg_count != ev->payload_count) {
                char msg[256];
                snprintf(msg, sizeof(msg), "%s.%s expects %d argument(s) but got %d",
                         ec->enum_name, ec->variant_name, ev->payload_count, ec->arg_count);
                emit_error(ctx, IRON_ERR_PATTERN_ARITY, ec->span, msg, NULL);
                ec->resolved_type = enum_type;
                result = enum_type;
                break;
            }
            /* Type-check each argument against variant payload types */
            Iron_Type **ptypes = enum_type->enu.variant_payload_types
                                 ? enum_type->enu.variant_payload_types[vi] : NULL;
            for (int j = 0; j < ec->arg_count; j++) {
                /* The payload type shapes the argument (a literal, a
                 * lambda) and accepts what a parameter of that type would:
                 * an implementor for an interface payload (#261). */
                Iron_Type *arg_t = check_expected(ctx, &ec->args[j], ptypes ? ptypes[j] : NULL, "the element", false);
                if (ptypes && ptypes[j] && arg_t &&
                    arg_t->kind != IRON_TYPE_ERROR && ptypes[j]->kind != IRON_TYPE_ERROR) {
                    if (!iron_type_equals(arg_t, ptypes[j]) &&
                        !types_assignable(ptypes[j], arg_t) &&
                        !is_int_literal_narrowing(ptypes[j], arg_t, ec->args[j])) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "argument %d to %s.%s: expected %s but got %s",
                                 j + 1, ec->enum_name, ec->variant_name,
                                 iron_type_to_string(ptypes[j], ctx->arena),
                                 iron_type_to_string(arg_t, ctx->arena));
                        emit_error(ctx, IRON_ERR_ARG_TYPE, ec->span, msg, NULL);
                    }
                }
            }
            ec->resolved_type = enum_type;
            result = enum_type;
            break;
        }

        /* HARD-04: graceful poison return on parser ErrorNode — downstream
         * passes see IRON_TYPE_ERROR and propagate it silently. */
        case IRON_NODE_ERROR:
            result = iron_type_make_primitive(IRON_TYPE_ERROR);
            break;

        /* A value match that could not be lowered: reported there (E0398,
         * match_value.c). One that pass never saw must not go on to
         * lowering as a value of no type. */
        case IRON_NODE_MATCH_EXPR:
            if (!((Iron_MatchExpr *)node)->reported)
                emit_error(ctx, IRON_ERR_MATCH_VALUE_PLACE, node->span,
                           "a match cannot give a value here",
                           "bind the value of the match in a function body first");
            result = iron_type_make_primitive(IRON_TYPE_ERROR);
            break;

        /* A nullable type written where a value goes (`val x = [Int?]`):
         * the parser reads `T?` between brackets as a type (#289). */
        case IRON_NODE_TYPE_ANNOTATION:
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, node->span,
                       "a type is not a value", NULL);
            result = iron_type_make_primitive(IRON_TYPE_ERROR);
            break;

        /* -Wswitch-enum opt-out: check_expr only handles expression node kinds;
         * statement/declaration kinds reach this arm if an upstream caller
         * passes them in by mistake and get an IRON_TYPE_ERROR result that
         * surfaces as a type-mismatch downstream. */
        default:
            result = iron_type_make_primitive(IRON_TYPE_ERROR);
            break;
    }

    if (!result) result = iron_type_make_primitive(IRON_TYPE_ERROR);
    /* A construct whose type arguments its other payloads fixed
     * (`Tree.Node(Tree.Leaf, 1, Tree.Leaf)` is a Tree[Int]) gives them to
     * the unit variants among its arguments, which were checked before the
     * inference and left a Tree[unknown] (C that did not compile). */
    if (node && node->kind == IRON_NODE_ENUM_CONSTRUCT && result->kind == IRON_TYPE_ENUM &&
        result->enu.mangled_name && !strstr(result->enu.mangled_name, "_unknown"))
        fill_open_payload_constructs(node, result, 0);
    return result;
}

/* Wrapper around check_expr that threads an expected type into the
 * empty array literal inference path. For an empty literal `[]` with
 * an expected `[T]` context, the literal's resolved_type is set to the
 * expected type directly (bypassing the element-loop that would produce
 * IRON_TYPE_ERROR because there are no elements to infer from).
 *
 * All other cases delegate to plain check_expr. Callers that pass
 * expected == NULL get identical behavior to check_expr.
 *
 * Used by: val and var decl (vd->init), call arg (ce->args[i]), return (rs->value),
 * assignment (as->value). Other check_expr callers remain unchanged.
 */
static Iron_Type *check_expected_value(TypeCtx *ctx, Iron_Node *node,
                                            Iron_Type *expected) {
    Iron_Type *target = expected;
    while (target && target->kind == IRON_TYPE_NULLABLE) target = target->nullable.inner;
    if (node && target && target->kind == IRON_TYPE_FUNC && target->func.is_threadsafe)
        thread_store(ctx, node);
    /* HARD-05: cancel poll at expected-type walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) {
        return iron_type_make_primitive(IRON_TYPE_VOID);
    }
    if (node && node->kind == IRON_NODE_LAMBDA && expected &&
        expected->kind == IRON_TYPE_FUNC) {
        ctx->lambda_expected_type = expected;
    }
    /* A literal where a T? is expected is typed as a T (then wrapped):
     * `f([["a"], []])` for a `[[String]]?` parameter, `Mb.So(null)` for an
     * `Mb[Int?]?`. So is an `rc` expression where an `rc T?` is expected:
     * `rc Cell()` for an `rc Cell[Int]?`, `rc []` for an `rc [Int]?`. */
    if (node && expected && expected->kind == IRON_TYPE_NULLABLE &&
        expected->nullable.inner &&
        (node->kind == IRON_NODE_ARRAY_LIT || node->kind == IRON_NODE_ENUM_CONSTRUCT ||
         (node->kind == IRON_NODE_RC && expected->nullable.inner->kind == IRON_TYPE_RC)))
        expected = expected->nullable.inner;
    /* `weak null` takes the weak type expected of it (a return, an
     * argument, a field, an element), as an annotated binding does: its
     * own type has no referent. */
    if (node && node->kind == IRON_NODE_WEAK_RC_NULL && expected &&
        !((Iron_WeakRcNullExpr *)node)->is_alloc_form) {
        Iron_Type *wt = expected->kind == IRON_TYPE_NULLABLE ? expected->nullable.inner
                                                             : expected;
        if (wt && wt->kind == IRON_TYPE_WEAK_RC) {
            (void)check_expr(ctx, node);
            ((Iron_WeakRcNullExpr *)node)->resolved_type = wt;
            return wt;
        }
    }
    /* A generic enum construct whose payload leaves type arguments open
     * (`Maybe.Nothing`, `Result.Ok(1)`) takes them from the expected type
     * of a return, an argument or an assignment, as an annotated `val`
     * initializer does. Arguments the payload did fix must agree. */
    if (node && node->kind == IRON_NODE_ENUM_CONSTRUCT && expected &&
        expected->kind == IRON_TYPE_ENUM && expected->enu.mangled_name) {
        ctx->enum_construct_expected = expected;
        Iron_Type *t = check_expr(ctx, node);
        ctx->enum_construct_expected = NULL;
        if (t && t->kind == IRON_TYPE_ENUM && t->enu.decl == expected->enu.decl &&
            t != expected) {
            bool open = !t->enu.type_args ||
                        t->enu.type_arg_count != expected->enu.type_arg_count;
            bool agree = true;
            int n = t->enu.type_arg_count < expected->enu.type_arg_count
                        ? t->enu.type_arg_count : expected->enu.type_arg_count;
            for (int i = 0; t->enu.type_args && i < n; i++) {
                Iron_Type *a = t->enu.type_args[i];
                Iron_Type *e = expected->enu.type_args ? expected->enu.type_args[i] : NULL;
                if (!a) open = true;
                /* an argument itself left open (`Opt.Some(Opt.None)`) */
                else if (a->kind == IRON_TYPE_ENUM && a->enu.mangled_name &&
                         strstr(a->enu.mangled_name, "_unknown") && e &&
                         e->kind == IRON_TYPE_ENUM && e->enu.decl == a->enu.decl)
                    open = true;
                else if (!e || !iron_type_equals(a, e)) agree = false;
            }
            if (open && agree) {
                ((Iron_EnumConstruct *)node)->resolved_type = expected;
                fill_open_payload_constructs(node, expected, 0);
                return expected;
            }
        }
        return t;
    }
    /* A generic construction or call takes the type arguments it leaves
     * open from the expected type (#626); under `rc`, from the handle's
     * pointee. */
    if (node && expected && (node->kind == IRON_NODE_CALL || node->kind == IRON_NODE_CONSTRUCT ||
                             is_box_null_call(node))) {
        ctx->expected_node = node;
        ctx->expected_type = expected;
        Iron_Type *t = check_expr(ctx, node);
        take_expected(ctx, node);
        return t;
    }
    if (node && node->kind == IRON_NODE_RC && expected && type_is_rc_list(expected)) {
        /* A literal already wrapped by a check without this expected type
         * (an argument typed before its method was known, a payload or a
         * field typed before the instance existed) kept its elements' type
         * for good: `shared [false]` where a `shared [Bool?]` is expected,
         * `shared [A(1)]` where a `shared [I]` is (#1256, #1257). It is
         * unwrapped and checked again against the expected list type. */
        Iron_RcExpr *re = (Iron_RcExpr *)node;
        if (re->list_literal && re->inner && re->inner->kind == IRON_NODE_CONSTRUCT &&
            re->resolved_type && !iron_type_equals(re->resolved_type, expected))
            re->inner = re->list_literal;
    }
    if (node && expected && node->kind == IRON_NODE_RC && expected->kind == IRON_TYPE_RC &&
        expected->rc.inner && ((Iron_RcExpr *)node)->inner &&
        (((Iron_RcExpr *)node)->inner->kind == IRON_NODE_CALL ||
         ((Iron_RcExpr *)node)->inner->kind == IRON_NODE_CONSTRUCT)) {
        ctx->expected_node = ((Iron_RcExpr *)node)->inner;
        ctx->expected_type = expected->rc.inner;
        Iron_Type *t = check_expr(ctx, node);
        take_expected(ctx, ((Iron_RcExpr *)node)->inner);
        return t;
    }
    /* `rc [..]` against an `rc [T]` annotation: the literal inside takes
     * the annotated list type, as a plain literal would (#201). */
    if (node && node->kind == IRON_NODE_RC && expected && type_is_rc_list(expected)) {
        Iron_RcExpr *re = (Iron_RcExpr *)node;
        if (re->inner && re->inner->kind == IRON_NODE_ARRAY_LIT &&
            expected->rc.inner->object.decl->field_count > 0) {
            Iron_Field *f0 = (Iron_Field *)expected->rc.inner->object.decl->fields[0];
            Iron_Type *lt = f0 ? f0->resolved_type : NULL;
            if (lt && lt->kind == IRON_TYPE_ARRAY)
                check_expected(ctx, &re->inner, lt, "the element", false);
        }
        return check_expr(ctx, node);
    }
    /* A tuple literal where a tuple is expected (an annotation, a return,
     * an argument) types each element against its component, so `null`
     * and a plain `T` fill a `T?` component as they fill a `T?` binding:
     * `return (null, "n")` from a function returning `(Int?, String)`.
     * A generic construction or call among the elements takes the type
     * arguments it leaves open from its component the same way (#626):
     * `return (Map(), null)` as a `(Map[String, Int], Int?)`. */
    if (node && node->kind == IRON_NODE_ARRAY_LIT && expected &&
        expected->kind == IRON_TYPE_TUPLE) {
        Iron_ArrayLit *al = (Iron_ArrayLit *)node;
        if (al->type_ann && al->type_ann->kind == IRON_NODE_TYPE_ANNOTATION &&
            ((Iron_TypeAnnotation *)al->type_ann)->is_tuple &&
            al->element_count == expected->tuple.elem_count) {
            bool fits = true;
            for (int i = 0; i < al->element_count; i++) {
                Iron_Type *et = check_expected(ctx, &al->elements[i], expected->tuple.elem_types[i], "the element", false);
                /* An integer or float literal takes a narrower numeric
                 * component, as it does a narrower binding. */
                if (et && is_int_literal_narrowing(expected->tuple.elem_types[i], et, al->elements[i])) {
                    ((Iron_ExprNode *)al->elements[i])->resolved_type = expected->tuple.elem_types[i];
                    et = expected->tuple.elem_types[i];
                }
                if (!et || et->kind == IRON_TYPE_ERROR ||
                    !types_assignable(expected->tuple.elem_types[i], et))
                    fits = false;
            }
            if (fits) {
                al->resolved_type = expected;
                return expected;
            }
            /* A component that does not fit: the literal keeps its own
             * tuple type, with each element still typed against its
             * component, so the mismatch names the inferred instance. */
            al->context_type = expected;
        }
        return check_expr(ctx, node);
    }
    if (node && node->kind == IRON_NODE_ARRAY_LIT && expected &&
        expected->kind == IRON_TYPE_ARRAY) {
        Iron_ArrayLit *al = (Iron_ArrayLit *)node;
        if (al->element_count == 0) {
            al->resolved_type = expected;
            al->context_type = expected;
            return expected;
        }
        /* A non-empty dynamic literal takes the expected list type when
         * every element fits its element type (an interface list built
         * from different implementors, a list of empty lists). */
        if (!al->type_ann && !al->size && expected->array.size < 0 &&
            !expected->array.is_bounded && expected->array.elem) {
            bool fits = true;
            for (int i = 0; i < al->element_count; i++) {
                Iron_Type *et = check_expected(ctx, &al->elements[i], expected->array.elem, "the element", false);
                if (!et || et->kind == IRON_TYPE_ERROR ||
                    !types_assignable(expected->array.elem, et)) {
                    fits = false;
                    break;
                }
            }
            if (fits) {
                al->resolved_type = expected;
                al->context_type = expected;
                return expected;
            }
        }
        /* A literal with exactly N fitting elements is a `[T; N]` where one
         * is expected (a fixed-size return or annotation); with at most N it
         * is a `[T; <=N]` where a bounded vector is expected. */
        if (!al->type_ann && !al->size && expected->array.size >= 0 &&
            expected->array.elem &&
            (expected->array.is_bounded ? al->element_count <= expected->array.size
                                        : al->element_count == expected->array.size)) {
            bool fits = true;
            for (int i = 0; i < al->element_count; i++) {
                Iron_Type *et = check_expected(ctx, &al->elements[i], expected->array.elem, "the element", false);
                if (!et || et->kind == IRON_TYPE_ERROR ||
                    !types_assignable(expected->array.elem, et)) {
                    fits = false;
                    break;
                }
            }
            if (fits) {
                al->resolved_type = expected;
                al->context_type = expected;
                return expected;
            }
        }
    }
    return check_expr(ctx, node);
}

/* A checked pointer context creates a typed address node. Keeping the
 * operand intact lets lowering, escape analysis and loans inspect its place.
 * Only a call parameter can lend storage inside a growable list. */
static const char *place_name(Iron_Node *node) {
    if (node && node->kind == IRON_NODE_IDENT) return ((Iron_Ident *)node)->name;
    if (node && node->kind == IRON_NODE_FIELD_ACCESS) return ((Iron_FieldAccess *)node)->field;
    return "the value";
}

static Iron_Type *check_expected(TypeCtx *ctx, Iron_Node **slot, Iron_Type *expected,
                                 const char *destination, bool call_parameter) {
    Iron_Node *place = *slot;
    /* Generic instantiation repeats resolution and checking on the same AST. */
    if (place && place->kind == IRON_NODE_UNARY &&
        ((Iron_UnaryExpr *)place)->op == IRON_OP_IMPLICIT_ADDRESS) {
        place = ((Iron_UnaryExpr *)place)->operand;
        *slot = place;
    }
    Iron_Type *at = check_expected_value(ctx, place, expected);
    Iron_Type *pt = expected && expected->kind == IRON_TYPE_NULLABLE
                        ? expected->nullable.inner : expected;
    if (!place || !at || !pt || pt->kind != IRON_TYPE_PTR ||
        (pt->ptr.is_unchecked && call_parameter) || at->kind == IRON_TYPE_ERROR || at->kind == IRON_TYPE_PTR) return at;
    Iron_Type *inner = at->kind == IRON_TYPE_RC ? at->rc.inner :
                       at->kind == IRON_TYPE_WEAK_RC ? at->weak_rc.inner : NULL;
    if (!iron_type_equals(pt->ptr.pointee, at) &&
        !(inner && iron_type_equals(pt->ptr.pointee, inner))) return at;

    char why[512];
    snprintf(why, sizeof(why), "the address of `%s` is taken here because %s has type `%s`",
             iron_ownership_expr(place, ctx->arena), destination ? destination : "the destination",
             iron_type_to_string(expected, ctx->arena));
    const char *reason = iron_arena_strdup(ctx->arena, why, strlen(why));
    int code = 0;
    const char *message = NULL;
    if (pt->ptr.is_unchecked) {
        code = IRON_ERR_PTR_ADDRESS_NOT_UNCHECKED;
        message = "taking an address cannot produce an unchecked pointer";
    } else if (inner) {
        code = IRON_ERR_PTR_ADDRESS_OF_HANDLE;
        message = "cannot take the address of a shared handle or weak handle";
    } else if (!addressable_place(place)) {
        code = IRON_ERR_PTR_ADDRESS_OF_TEMPORARY;
        message = "cannot take address of rvalue (temporary or place without storage)";
    } else if (!call_parameter && address_roots_in_growable_list(place)) {
        code = IRON_ERR_PTR_INTO_LIST;
        message = "cannot take the address of a list element or its field because the list may reallocate";
    } else if (!call_parameter && place->kind == IRON_NODE_IDENT &&
               narrowing_get(ctx, ((Iron_Ident *)place)->name) &&
               ((Iron_Ident *)place)->resolved_sym && ((Iron_Ident *)place)->resolved_sym->is_mutable) {
        code = IRON_ERR_PTR_ADDRESS_OF_TEMPORARY;
        message = "cannot keep the address of a narrowed 'var'";
    }

    if (message) {
        emit_error(ctx, code, place->span, message, reason);
        return iron_type_make_primitive(IRON_TYPE_ERROR);
    }
    Iron_UnaryExpr *address = iron_arena_alloc(ctx->arena, sizeof(*address), _Alignof(Iron_UnaryExpr));
    if (!address) iron_oom_abort("implicit address");
    *address = (Iron_UnaryExpr){ .kind = IRON_NODE_UNARY, .span = place->span,
        .op = IRON_OP_IMPLICIT_ADDRESS, .operand = place, .address_reason = reason,
        .resolved_type = pt };
    *slot = (Iron_Node *)address;
    return address->resolved_type;
}

/* ── Statement type checking ─────────────────────────────────────────────── */

/* Does destroying a value of type `t` run code: a drop block, an rc /
 * weak rc field to release, or a by-value object field with a destructor? */
static bool type_has_destructor(TypeCtx *ctx, Iron_Type *t, int depth) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || depth > 16)
        return false;
    Iron_ObjectDecl *od = t->object.decl;
    int mn = 0;
    Iron_MethodDecl **ms = iron_method_index_type_methods(tc_methods(ctx), od->name, &mn);
    for (int i = 0; i < mn; i++)
        if (ms[i]->is_drop) return true;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = f ? f->resolved_type : NULL;
        if (!ft) continue;
        if (ft->kind == IRON_TYPE_RC || ft->kind == IRON_TYPE_WEAK_RC) return true;
        if (type_has_destructor(ctx, ft, depth + 1)) return true;
    }
    return false;
}

static void check_pool(TypeCtx *ctx, Iron_Node *expr) {
    if (!expr) return;
    Iron_Type *type = check_expr(ctx, expr);
    if (!type || type->kind != IRON_TYPE_OBJECT || !type->object.decl ||
        strcmp(type->object.decl->name, "Pool") != 0) {
        emit_error(ctx, IRON_ERR_POOL_UNSUPPORTED, expr->span,
                   "expected a Pool for the worker pool argument",
                   "create a worker pool with Pool(name, workers)");
    }
}

static void check_bool_condition(TypeCtx *ctx, Iron_Type *type, Iron_Span span, const char *message) {
    if (!type || type->kind == IRON_TYPE_BOOL || type->kind == IRON_TYPE_ERROR) return;
    if (type->kind == IRON_TYPE_SIMD && type->simd.mask) {
        emit_error(ctx, IRON_ERR_SIMD_CONDITION, span, message, "use m.any(), m.all() or m.none()");
    } else {
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, span, message, NULL);
    }
}

/* The names of a tuple destructure `val (a, b, ...)` take the components
 * of `tuple_type` (the written type, or the initializer's). Returns the
 * type the declaration keeps. A local defines its names in the current
 * scope; a global updates the symbols the resolver defined. */
/* A binding without a written type takes its initializer's type; that type
 * must be complete (#1208). `val x = null`, `val (a, b) = (Mb.No, 1)` or
 * `val w = weak null` leave a part of it open that nothing after the
 * binding decides, so they are E0229 here, as `val xs = []` is, instead of
 * a confusing mismatch at a later use or none at all. Returns the type to
 * bind: the error type after the report. */
static Iron_Type *binding_type_complete(TypeCtx *ctx, Iron_Type *t, Iron_Span span,
                                        const char *kw, const char *name,
                                        Iron_ValDecl *destructure, int errs_before) {
    if (!type_has_hole(t)) return t;
    /* An initializer that failed to check reported why already. */
    if (ctx->diags->error_count > errs_before) return iron_type_make_primitive(IRON_TYPE_ERROR);
    char msg[256], help[256];
    const char *what = name;
    int component = -1;
    if (destructure && t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < destructure->binding_count && i < t->tuple.elem_count; i++) {
            if (type_has_hole(t->tuple.elem_types[i])) {
                what = destructure->binding_names[i];
                component = i;
                break;
            }
        }
    }
    if (what)
        snprintf(msg, sizeof(msg), "cannot infer the type of '%s'", what);
    else if (component >= 0)   /* a `_` in the pattern */
        snprintf(msg, sizeof(msg), "cannot infer the type of component %d of the tuple",
                 component + 1);
    else
        snprintf(msg, sizeof(msg), "cannot infer the type of this binding");
    if (destructure)
        snprintf(help, sizeof(help),
                 "its value (`null`, `[]`, `weak null` or a variant without payload) "
                 "has no type of its own: write the tuple's type, e.g. "
                 "`%s (a, b): (Int?, Int) = (null, 1)`", kw);
    else
        snprintf(help, sizeof(help),
                 "its value (`null`, `[]`, `weak null` or a variant without payload) "
                 "has no type of its own: add a type annotation, e.g. `%s %s: T = ...`",
                 kw, name ? name : "x");
    emit_error(ctx, IRON_ERR_EMPTY_LITERAL_NO_TYPE, span,
               iron_arena_strdup(ctx->arena, msg, strlen(msg)),
               iron_arena_strdup(ctx->arena, help, strlen(help)));
    return iron_type_make_primitive(IRON_TYPE_ERROR);
}

static Iron_Type *define_destructured(TypeCtx *ctx, Iron_ValDecl *vd,
                                      Iron_Type *tuple_type, bool global) {
    Iron_Type *err_ty = iron_type_make_primitive(IRON_TYPE_ERROR);
    Iron_Type *result = tuple_type;
    if (!tuple_type || tuple_type->kind == IRON_TYPE_ERROR) {
        result = err_ty;
    } else if (tuple_type->kind != IRON_TYPE_TUPLE) {
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, vd->type_ann ? vd->type_ann->span : vd->span,
                   vd->type_ann ? "the type of a tuple destructure must be a tuple type"
                                : "tuple destructure requires a tuple-typed initializer",
                   NULL);
        result = err_ty;
    } else if (tuple_type->tuple.elem_count != vd->binding_count) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "tuple destructure expects %d binding(s) but found %d",
                 tuple_type->tuple.elem_count, vd->binding_count);
        const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, vd->span,
                   msg_copy ? msg_copy : "analyzer error", NULL);
    }
    for (int i = 0; i < vd->binding_count; i++) {
        if (!vd->binding_names[i]) continue;  /* wildcard */
        Iron_Type *t = err_ty;
        if (result->kind == IRON_TYPE_TUPLE && i < result->tuple.elem_count)
            t = result->tuple.elem_types[i];
        if (global) {
            Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, vd->binding_names[i]);
            if (sym && sym->decl_node == (Iron_Node *)vd) sym->type = t;
        } else {
            tc_define(ctx, vd->binding_names[i], IRON_SYM_VARIABLE,
                      (Iron_Node *)vd, vd->span, false, t);
        }
    }
    return result;
}

/* `name = value` written by iron_match_value_lower for an arm of a match
 * that gives a value (manual 4.7.1). The binding has the type of its
 * annotation, or of the first arm that gives a value; every other arm is
 * an assignment to a binding of that type, with the rules of assignment. */
static void check_match_arm_value(TypeCtx *ctx, Iron_AssignStmt *as) {
    Iron_Symbol *sym = as->target && as->target->kind == IRON_NODE_IDENT
        ? tc_lookup(ctx, ((Iron_Ident *)as->target)->name) : NULL;
    Iron_VarDecl *vd = sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_VAR_DECL &&
                       ((Iron_VarDecl *)sym->decl_node)->match_result
        ? (Iron_VarDecl *)sym->decl_node : NULL;
    int first = ctx->diags->count;
    bool inferred = vd && !vd->type_ann;
    if (vd && !vd->declared_type) {
        /* The first arm that gives a value: as `var name = value`. */
        int errs_before = ctx->diags->error_count;
        reject_type_as_value(ctx, as->value);
        Iron_Type *vt = check_expected(ctx, &as->value, NULL, vd->name, false);
        if (vt && vt->kind == IRON_TYPE_VOID) {
            emit_error(ctx, IRON_ERR_MATCH_ARM_NO_VALUE, as->value->span,
                       "this arm of a match that gives a value gives nothing",
                       "end the arm in a value, or leave with `return`, `break` or `continue`");
            vt = iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        if (vt && type_has_hole(vt) && strncmp(vd->name, "__match_", 8) == 0) {
            if (ctx->diags->error_count == errs_before)
                emit_error(ctx, IRON_ERR_EMPTY_LITERAL_NO_TYPE, as->value->span,
                           "cannot infer the type of the value of this match",
                           "the first arm's value (`null`, `[]`, `weak null` or a variant "
                           "without payload) has no type of its own: bind the match with a "
                           "type, `val m: T = match ...`");
            vt = iron_type_make_primitive(IRON_TYPE_ERROR);
        } else if (vt) {
            vt = binding_type_complete(ctx, vt, as->value->span, vd->match_val ? "val" : "var",
                                       vd->name, NULL, errs_before);
        }
        if (vt && type_has_destructor(ctx, vt, 0)) {
            emit_error(ctx, IRON_ERR_DROP_BINDING_UNINIT, as->value->span,
                       "a match cannot give a value of a type with a destructor",
                       "a destructor must never run on an unset binding, and an arm "
                       "may leave before the value exists: return the match from a "
                       "function (`return match ...`) and bind the call");
        }
        if (vt && vt->kind == IRON_TYPE_OBJECT && vt->object.decl && vt->object.decl->is_nocopy &&
            (as->value->kind == IRON_NODE_IDENT || as->value->kind == IRON_NODE_INDEX ||
             as->value->kind == IRON_NODE_FIELD_ACCESS) && !iron_lent_parameter(as->value))
            iron_report_nocopy(ctx->diags, ctx->arena, as->value, as->value->span, true, vt,
                               "assignment",
                               "read the original value through a pointer (`*T`), or allocate it with `shared`");
        vd->declared_type = vt;
        sym->type = vt;
        if (as->target->kind == IRON_NODE_IDENT) {
            Iron_Ident *tid = (Iron_Ident *)as->target;
            if (tid->resolved_sym) tid->resolved_sym->type = vt;
            tid->resolved_type = vt;
        }
        return;
    }
    Iron_Type *want = vd ? vd->declared_type : NULL;
    ctx->in_match_arm_value = true;
    check_stmt(ctx, (Iron_Node *)as);
    ctx->in_match_arm_value = false;
    Iron_Type *got = as->value ? ((Iron_ExprNode *)as->value)->resolved_type : NULL;
    /* A mismatch against a type the arms chose themselves is a
     * disagreement between arms, not with a declaration. */
    for (int i = first; i < ctx->diags->count; i++) {
        Iron_Diagnostic *d = &ctx->diags->items[i];
        if (d->level != IRON_DIAG_ERROR) continue;
        if (d->code != IRON_ERR_TYPE_MISMATCH && d->code != IRON_ERR_TYPE_MISMATCH_LITERAL) continue;
        if (got && got->kind == IRON_TYPE_VOID) {
            d->code = IRON_ERR_MATCH_ARM_NO_VALUE;
            d->message = "this arm of a match that gives a value gives nothing";
            d->suggestion = "end the arm in a value, or leave with `return`, `break` or `continue`";
        } else if (inferred && want && got) {
            char msg[384];
            snprintf(msg, sizeof msg,
                     "the arms of this match give different types: this arm gives '%s', "
                     "the first gives '%s'",
                     iron_type_to_string(got, ctx->arena), iron_type_to_string(want, ctx->arena));
            const char *m = iron_arena_strdup(ctx->arena, msg, strlen(msg));
            if (!m) continue;
            d->code = IRON_ERR_MATCH_ARM_TYPES;
            d->message = m;
            d->suggestion = "every arm gives a value of the type of the first; for a wider type "
                            "(an optional, an interface), declare it: `val x: T = match ...`";
        }
    }
}

static void check_stmt(TypeCtx *ctx, Iron_Node *node) {
    if (!node) return;
    /* HARD-05: cancel poll at recursive statement walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)node;
            tc_push_scope(ctx, IRON_SCOPE_BLOCK);
            check_block_stmts(ctx, b->stmts, b->stmt_count);
            tc_pop_scope(ctx);
            break;
        }

        /* Phase 4 Plan 04-01 (EDIT-07) note: VAL_DECL / VAR_DECL use the
         * literal-narrowing emit_type_mismatch_maybe_literal helper below
         * to narrow literal-position mismatches to IRON_ERR_TYPE_MISMATCH_LITERAL
         * (code 235) with retyped-literal .suggestion. See helper definition
         * above emit_type_mismatch. */
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            int errs_before = ctx->diags->error_count;

            /* A tuple destructure `val (a, b, ...) = expr` without a type:
             * each name takes its element of the initializer's type. With
             * a type written after the pattern, the initializer is checked
             * against it below exactly as for `val x: T = expr`, and the
             * names take the written components. */
            if (vd->binding_count > 0 && !vd->type_ann) {
                Iron_Type *init_type = vd->init
                    ? check_expr(ctx, vd->init)
                    : iron_type_make_primitive(IRON_TYPE_ERROR);
                init_type = binding_type_complete(ctx, init_type, vd->span, "val", NULL, vd,
                                                  errs_before);
                vd->declared_type = define_destructured(ctx, vd, init_type, false);
                break;
            }

            Iron_Type *decl_type = NULL;

            if (vd->type_ann) {
                decl_type = resolve_type_annotation(ctx, vd->type_ann);
            }

            Iron_Type *init_type = NULL;
            if (vd->init) {
                if (vd->init->kind == IRON_NODE_SPAWN) {
                    /* val h = spawn(...) { body } -- spawn as handle init */
                    check_stmt(ctx, vd->init);  /* processes the spawn node (handle_name already set) */
                    init_type = task_type(ctx, ((Iron_SpawnStmt *)vd->init)->result_type);
                } else {
                    /* Thread the annotation like VAR_DECL does, so
                     * `val xs: [T] = []` infers its element type instead of
                     * failing E0229 (W0613 tells users to write exactly this). */
                    reject_type_as_value(ctx, vd->init);
                    init_type = check_expected(ctx, &vd->init, decl_type, vd->name, false);
                }
            }

            if (!decl_type && init_type) {
                decl_type = binding_type_complete(ctx, init_type, vd->span, "val",
                                                  vd->name, NULL, errs_before);
            } else if (decl_type && init_type) {
                /* Context-directed generic enum completion: if the construct has
                 * unresolved type args, fill them in from the declared type. */
                maybe_fill_missing_generic_args(vd->init, decl_type);
                /* A construct that failed to check (an unknown variant, a
                 * wrong payload count) has no resolved_type: keep the error
                 * type it returned instead of a NULL type. */
                if (vd->init && vd->init->kind == IRON_NODE_ENUM_CONSTRUCT &&
                    ((Iron_EnumConstruct *)vd->init)->resolved_type)
                    init_type = ((Iron_EnumConstruct *)vd->init)->resolved_type;

                /* Phase 37 (4.3 Box completion): `Box.null()` carries no
                 * call-site element; the binding annotation is the elem
                 * channel (see the Box.null ctor arm). Backfill the ctor's
                 * resolved_type so HIR->LIR lowers the call to the per-T
                 * helper Iron_Box_<elemC>_null_val. The ctor result type is
                 * a per-call fresh object type, so the mutation is local to
                 * this initializer. */
                if (decl_type->kind == IRON_TYPE_OBJECT &&
                    init_type->kind == IRON_TYPE_OBJECT &&
                    decl_type->object.decl &&
                    decl_type->object.decl == init_type->object.decl &&
                    decl_type->object.decl->name &&
                    strcmp(decl_type->object.decl->name, "Box") == 0 &&
                    decl_type->object.elem && !init_type->object.elem &&
                    vd->init && vd->init->kind == IRON_NODE_METHOD_CALL) {
                    init_type->object.elem = decl_type->object.elem;
                }

                init_type = type_bounded_vector_literal(ctx, decl_type, init_type, vd->init);
                if (init_type->kind != IRON_TYPE_ERROR &&
                    decl_type->kind != IRON_TYPE_ERROR &&
                    !types_assignable(decl_type, init_type) &&
                    !is_int_literal_narrowing(decl_type, init_type, vd->init) &&
            !literal_range_error(ctx, decl_type, init_type, vd->init)) {
                    /* Phase 20 PTR-13: null literal assigned to non-nullable
                     * pointer type. Emit IRON_ERR_PTR_NULL_DEREF=272 with the
                     * spec-locked substring "non-nullable pointer" and a hint
                     * pointing to the `?*T` nullable variant. The check for
                     * IRON_TYPE_NULLABLE inner=PTR is intentionally absent on
                     * decl_type because that path goes through types_assignable
                     * cleanly via NULL-handling on nullables. */
                    Iron_Span lit_span = (vd->init) ? vd->init->span : vd->span;
                    if (decl_type->kind == IRON_TYPE_PTR &&
                        init_type->kind == IRON_TYPE_PTR &&
                        decl_type->ptr.is_unchecked != init_type->ptr.is_unchecked) {
                        /* Phase 25 PTR-02/03 (Plan 25-01): cross-regime pointer assignment.
                         * Emit E0289 IRON_ERR_PTR_REGIME_MISMATCH with §4.3-§4.4 spec hint.
                         * Specificity over E0202: programmer needs to know it's a regime
                         * crossing, not a T mismatch (RESEARCH Specifics). */
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot assign '%s' to '%s': "
                                 "checked and unchecked pointer regimes are disjoint",
                                 iron_type_to_string(init_type, ctx->arena),
                                 iron_type_to_string(decl_type, ctx->arena));
                        emit_error(ctx, IRON_ERR_PTR_REGIME_MISMATCH, lit_span,
                                   msg,
                                   "checked (*T) and unchecked (*unchecked T) pointers do not convert into each other; get an *unchecked T from Box.unwrap()");
                    } else if (decl_type->kind == IRON_TYPE_PTR &&
                        init_type->kind == IRON_TYPE_NULL) {
                        const char *pt_str = iron_type_to_string(decl_type, ctx->arena);
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot assign null to non-nullable pointer "
                                 "type '%s'", pt_str ? pt_str : "*T");
                        emit_error(ctx, IRON_ERR_PTR_NULL_DEREF, lit_span,
                                   msg,
                                   "use '?*T' for the nullable pointer variant");
                    } else if (decl_type->kind == IRON_TYPE_ARRAY && init_type->kind == IRON_TYPE_ARRAY &&
                               decl_type->array.size >= 0 && init_type->array.size >= 0 &&
                               decl_type->array.is_bounded != init_type->array.is_bounded) {
                        /* Phase 23 VEC-283: specialize bounded<->strict cross-assign.
                         * §3.3: [T; <=N] and [T; N] are disjoint types. */
                        emit_error(ctx, IRON_ERR_VEC_BOUNDED_TO_FIXED_FORBIDDEN, lit_span,
                                   "cannot assign bounded vector to strict array or vice versa",
                                   "a bounded vector [T; <=N] and a fixed array [T; N] are different types: declare the binding with the kind of the value");
                    } else if (decl_type->kind == IRON_TYPE_ARRAY &&
                               decl_type->array.size >= 0 && !decl_type->array.is_bounded &&
                               vd->init && vd->init->kind == IRON_NODE_ARRAY_LIT) {
                        /* Phase 23 VEC-04: strict array declared with literal.
                         * The literal's inferred type is [T] (dynamic, size=-1) so
                         * types_assignable rejected it. Two sub-cases:
                         *   - element count matches size → valid; suppress E0202.
                         *   - element count differs → emit VEC-04 specialization (E0282).
                         * §3.3: [T; N] requires exactly N elements in the initializer. */
                        Iron_ArrayLit *al = (Iron_ArrayLit *)vd->init;
                        if (al->element_count != decl_type->array.size) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "array literal has %d element(s) but '[%s; %d]' requires exactly %d",
                                     al->element_count,
                                     decl_type->array.elem
                                         ? iron_type_to_string(decl_type->array.elem, ctx->arena) : "?",
                                     decl_type->array.size, decl_type->array.size);
                            const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                            if (!msg_copy) msg_copy = "array literal element count mismatch";
                            emit_error(ctx, IRON_ERR_VEC_STRICT_LENGTH_MISMATCH,
                                       vd->init->span, msg_copy,
                                       "give exactly N elements, or use a bounded vector [T; <=N] to hold fewer");
                        } else {
                            /* The literal is this [T; N] value: give it the
                             * declared type. Left as dynamic [T], the binding
                             * and the literal disagreed downstream (returning
                             * it was an internal return-type error, assigning
                             * it across an if an internal PHI error). Its
                             * elements must be T's (#677). */
                            if (array_lit_elems_fit(ctx, decl_type->array.elem, al))
                                al->resolved_type = decl_type;
                        }
                        /* If count matches, suppress the generic E0202: the literal is valid. */
                    } else {
                    /* Phase 4 Plan 04-01 (EDIT-07): narrow literal RHS to
                     * IRON_ERR_TYPE_MISMATCH_LITERAL=235 with retyped-literal
                     * .suggestion. Non-literal RHS stays at 202 with NULL.
                     *
                     * Phase 5 Plan 05-05 (D-07 fmt-clean gate): pass the
                     * literal RHS's span (not the whole decl's span) so
                     * the quickfix replaces only the literal text --
                     * the previous whole-decl span caused the quickfix
                     * to destroy the `val n: Int =` prefix. The 202
                     * general-form emit still uses vd->span below. */
                    emit_type_mismatch_maybe_literal(ctx, lit_span, decl_type,
                                                      init_type, vd->init);
                    }
                }
                /* Narrow literal type to match declaration (e.g., Int literal -> Int32) */
                if (is_int_literal_narrowing(decl_type, init_type, vd->init)) {
                    ((Iron_IntLit *)vd->init)->resolved_type = decl_type;
                }
            }

            /* Phase 24 DROP-08 (Plan 24-02): nocopy type assigned by value — E0286.
             * Site (a): IRON_NODE_VAL_DECL. Only fires when the init is an IDENT
             * (copying from an existing binding). Constructors, call-returns, and
             * heap-allocs are moves/initializations — not copies — so they are safe
             * for nocopy types. */
            if (init_type && init_type->kind == IRON_TYPE_OBJECT &&
                init_type->object.decl && init_type->object.decl->is_nocopy &&
                (!decl_type || decl_type->kind == IRON_TYPE_OBJECT) &&
                vd->init && (vd->init->kind == IRON_NODE_IDENT ||
                             vd->init->kind == IRON_NODE_INDEX ||
                             vd->init->kind == IRON_NODE_FIELD_ACCESS) && !iron_lent_parameter(vd->init)) {
                iron_report_nocopy(ctx->diags, ctx->arena, vd->init, vd->init->span, true, init_type,
                                   "assignment", "read the original value through a pointer (`*T`), or allocate it with `shared`");
            }

            vd->declared_type = decl_type;
            if (vd->binding_count > 0) {
                vd->declared_type = define_destructured(ctx, vd, decl_type, false);
                break;
            }

            /* Define symbol in type-checker scope (immutable) */
            tc_define(ctx, vd->name, IRON_SYM_VARIABLE, (Iron_Node *)vd, vd->span,
                      false, decl_type);
            break;
        }

        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            int errs_before = ctx->diags->error_count;
            Iron_Type *decl_type = NULL;

            if (vd->type_ann) {
                decl_type = resolve_type_annotation(ctx, vd->type_ann);
            }
            if (vd->match_result) {
                /* The binding a value match stores into (manual 4.7.1). An
                 * arm may leave before it is set, so its type cannot have a
                 * destructor; without an annotation the first arm that
                 * gives a value gives the type (the ASSIGN case). */
                if (decl_type && type_has_destructor(ctx, decl_type, 0))
                    emit_error(ctx, IRON_ERR_DROP_BINDING_UNINIT, vd->span,
                               "a match cannot give a value of a type with a destructor",
                               "a destructor must never run on an unset binding, and an arm "
                               "may leave before the value exists: return the match from a "
                               "function (`return match ...`) and bind the call");
                vd->declared_type = decl_type;
                tc_define(ctx, vd->name, IRON_SYM_VARIABLE, (Iron_Node *)vd, vd->span,
                          !vd->match_val, decl_type);
                break;
            }
            /* The destructor runs at scope exit and on every reassignment,
             * so such a binding must hold a value from its declaration on. */
            if (!vd->init && decl_type && type_has_destructor(ctx, decl_type, 0)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "'%s' has a type with a destructor and needs an initializer",
                         vd->name ? vd->name : "binding");
                emit_error(ctx, IRON_ERR_DROP_BINDING_UNINIT, vd->span, msg,
                           "give it a value where it is declared; a destructor "
                           "must never run on an unset binding");
            }

            Iron_Type *init_type = NULL;
            if (vd->init) {
                if (vd->init->kind == IRON_NODE_SPAWN) {
                    /* var h = spawn(...) { body } -- spawn as handle init */
                    check_stmt(ctx, vd->init);
                    init_type = task_type(ctx, ((Iron_SpawnStmt *)vd->init)->result_type);
                } else {
                    reject_type_as_value(ctx, vd->init);
                    init_type = check_expected(ctx, &vd->init, decl_type, vd->name, false);
                }
            }

            if (!decl_type && init_type) {
                decl_type = binding_type_complete(ctx, init_type, vd->span, "var",
                                                  vd->name, NULL, errs_before);
            } else if (decl_type && init_type) {
                /* Context-directed generic enum completion: if the construct has
                 * unresolved type args, fill them in from the declared type. */
                maybe_fill_missing_generic_args(vd->init, decl_type);
                /* A construct that failed to check (an unknown variant, a
                 * wrong payload count) has no resolved_type: keep the error
                 * type it returned instead of a NULL type. */
                if (vd->init && vd->init->kind == IRON_NODE_ENUM_CONSTRUCT &&
                    ((Iron_EnumConstruct *)vd->init)->resolved_type)
                    init_type = ((Iron_EnumConstruct *)vd->init)->resolved_type;

                /* Phase 37 (4.3 Box completion): Box.null() elem backfill
                 * from the binding annotation — mirrors the VAL_DECL site. */
                if (decl_type->kind == IRON_TYPE_OBJECT &&
                    init_type->kind == IRON_TYPE_OBJECT &&
                    decl_type->object.decl &&
                    decl_type->object.decl == init_type->object.decl &&
                    decl_type->object.decl->name &&
                    strcmp(decl_type->object.decl->name, "Box") == 0 &&
                    decl_type->object.elem && !init_type->object.elem &&
                    vd->init && vd->init->kind == IRON_NODE_METHOD_CALL) {
                    init_type->object.elem = decl_type->object.elem;
                }

                init_type = type_bounded_vector_literal(ctx, decl_type, init_type, vd->init);
                if (init_type->kind != IRON_TYPE_ERROR &&
                    decl_type->kind != IRON_TYPE_ERROR &&
                    !types_assignable(decl_type, init_type) &&
                    !is_int_literal_narrowing(decl_type, init_type, vd->init) &&
            !literal_range_error(ctx, decl_type, init_type, vd->init)) {
                    /* Phase 20 PTR-13: null literal assigned to non-nullable
                     * pointer type. Emit IRON_ERR_PTR_NULL_DEREF=272 with the
                     * spec-locked substring "non-nullable pointer" and a hint
                     * pointing to the `?*T` nullable variant. The check for
                     * IRON_TYPE_NULLABLE inner=PTR is intentionally absent on
                     * decl_type because that path goes through types_assignable
                     * cleanly via NULL-handling on nullables. */
                    Iron_Span lit_span = (vd->init) ? vd->init->span : vd->span;
                    if (decl_type->kind == IRON_TYPE_PTR &&
                        init_type->kind == IRON_TYPE_PTR &&
                        decl_type->ptr.is_unchecked != init_type->ptr.is_unchecked) {
                        /* Phase 25 PTR-02/03 (Plan 25-01): cross-regime assignment at
                         * var declaration. E0289 IRON_ERR_PTR_REGIME_MISMATCH. */
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot assign '%s' to '%s': "
                                 "checked and unchecked pointer regimes are disjoint",
                                 iron_type_to_string(init_type, ctx->arena),
                                 iron_type_to_string(decl_type, ctx->arena));
                        emit_error(ctx, IRON_ERR_PTR_REGIME_MISMATCH, lit_span,
                                   msg,
                                   "checked (*T) and unchecked (*unchecked T) pointers do not convert into each other; get an *unchecked T from Box.unwrap()");
                    } else if (decl_type->kind == IRON_TYPE_ARRAY && init_type->kind == IRON_TYPE_ARRAY &&
                        decl_type->array.size >= 0 && init_type->array.size >= 0 &&
                        decl_type->array.is_bounded != init_type->array.is_bounded) {
                        /* Phase 23 VEC-283: specialize bounded<->strict cross-assign.
                         * §3.3: [T; <=N] and [T; N] are disjoint types. */
                        emit_error(ctx, IRON_ERR_VEC_BOUNDED_TO_FIXED_FORBIDDEN, lit_span,
                                   "cannot assign bounded vector to strict array or vice versa",
                                   "a bounded vector [T; <=N] and a fixed array [T; N] are different types: declare the binding with the kind of the value");
                    } else if (decl_type->kind == IRON_TYPE_ARRAY &&
                               decl_type->array.size >= 0 && !decl_type->array.is_bounded &&
                               vd->init && vd->init->kind == IRON_NODE_ARRAY_LIT) {
                        /* Phase 23 VEC-04: strict array declared with literal.
                         * The literal's inferred type is [T] (dynamic, size=-1) so
                         * types_assignable rejected it. Two sub-cases:
                         *   - element count matches size → valid; suppress E0202.
                         *   - element count differs → emit VEC-04 specialization (E0282).
                         * §3.3: [T; N] requires exactly N elements in the initializer. */
                        Iron_ArrayLit *al = (Iron_ArrayLit *)vd->init;
                        if (al->element_count != decl_type->array.size) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "array literal has %d element(s) but '[%s; %d]' requires exactly %d",
                                     al->element_count,
                                     decl_type->array.elem
                                         ? iron_type_to_string(decl_type->array.elem, ctx->arena) : "?",
                                     decl_type->array.size, decl_type->array.size);
                            const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                            if (!msg_copy) msg_copy = "array literal element count mismatch";
                            emit_error(ctx, IRON_ERR_VEC_STRICT_LENGTH_MISMATCH,
                                       vd->init->span, msg_copy,
                                       "give exactly N elements, or use a bounded vector [T; <=N] to hold fewer");
                        } else {
                            /* The literal is this [T; N] value: give it the
                             * declared type. Left as dynamic [T], the binding
                             * and the literal disagreed downstream (returning
                             * it was an internal return-type error, assigning
                             * it across an if an internal PHI error). */
                            al->resolved_type = decl_type;
                        }
                        /* If count matches, suppress the generic E0202: the literal is valid. */
                    } else if (decl_type->kind == IRON_TYPE_PTR &&
                        init_type->kind == IRON_TYPE_NULL) {
                        const char *pt_str = iron_type_to_string(decl_type, ctx->arena);
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot assign null to non-nullable pointer "
                                 "type '%s'", pt_str ? pt_str : "*T");
                        emit_error(ctx, IRON_ERR_PTR_NULL_DEREF, lit_span,
                                   msg,
                                   "use '?*T' for the nullable pointer variant");
                    } else {
                    /* Phase 4 Plan 04-01 (EDIT-07): narrow literal RHS to
                     * IRON_ERR_TYPE_MISMATCH_LITERAL=235 with retyped-literal
                     * .suggestion. Non-literal RHS stays at 202 with NULL.
                     *
                     * Phase 5 Plan 05-05 (D-07 fmt-clean gate): pass the
                     * literal RHS's span (not the whole decl's span) so
                     * the quickfix replaces only the literal text --
                     * the previous whole-decl span caused the quickfix
                     * to destroy the `val n: Int =` prefix. The 202
                     * general-form emit still uses vd->span below. */
                    emit_type_mismatch_maybe_literal(ctx, lit_span, decl_type,
                                                      init_type, vd->init);
                    }
                }
                /* Narrow literal type to match declaration (e.g., Int literal -> Int32) */
                if (is_int_literal_narrowing(decl_type, init_type, vd->init)) {
                    ((Iron_IntLit *)vd->init)->resolved_type = decl_type;
                }
            }

            /* Phase 24 DROP-08 (Plan 24-02): nocopy type assigned by value — E0286.
             * Site (a): IRON_NODE_VAR_DECL. Only fires when the init is an IDENT
             * (copy from an existing binding). Constructors and call-returns are moves. */
            if (init_type && init_type->kind == IRON_TYPE_OBJECT &&
                init_type->object.decl && init_type->object.decl->is_nocopy &&
                (!decl_type || decl_type->kind == IRON_TYPE_OBJECT) &&
                vd->init && (vd->init->kind == IRON_NODE_IDENT ||
                             vd->init->kind == IRON_NODE_INDEX ||
                             vd->init->kind == IRON_NODE_FIELD_ACCESS) && !iron_lent_parameter(vd->init)) {
                iron_report_nocopy(ctx->diags, ctx->arena, vd->init, vd->init->span, true, init_type,
                                   "assignment", "read the original value through a pointer (`*T`), or allocate it with `shared`");
            }

            vd->declared_type = decl_type;

            /* Define symbol in type-checker scope (mutable) */
            tc_define(ctx, vd->name, IRON_SYM_VARIABLE, (Iron_Node *)vd, vd->span,
                      true, decl_type);
            break;
        }

        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;

            bool arm_init = false;
            if (as->match_arm_value) {
                if (!ctx->in_match_arm_value) {
                    check_match_arm_value(ctx, as);
                    break;
                }
                arm_init = true;
                ctx->in_match_arm_value = false;
            }

            /* Only a variable, a field or an element is a place to store
             * into. Any other target (a tuple of names, a call result, a
             * literal, a slice, an operator expression) used to pass when
             * its type happened to fit the value and lowering then dropped
             * the store (#1814). An error node already carries its parse
             * error. Plain and compound assignment alike. */
            if (as->target && as->target->kind != IRON_NODE_ERROR &&
                !is_lvalue_expression(as->target)) {
                const char *msg;
                const char *help = "assign to a `var` binding, a field `obj.f` "
                                   "or an element `xs[i]`";
                bool is_tuple = false;
                if (as->target->kind == IRON_NODE_ARRAY_LIT) {
                    Iron_ArrayLit *al = (Iron_ArrayLit *)as->target;
                    is_tuple = al->type_ann &&
                               al->type_ann->kind == IRON_NODE_TYPE_ANNOTATION &&
                               ((Iron_TypeAnnotation *)al->type_ann)->is_tuple;
                }
                switch ((int)as->target->kind) {
                    case IRON_NODE_ARRAY_LIT:
                        msg = is_tuple
                            ? "cannot assign to a tuple: an assignment target is "
                              "a variable, a field or an element"
                            : "cannot assign to a literal: an assignment target is "
                              "a variable, a field or an element";
                        if (is_tuple)
                            help = "there is no assignment to several places at once: "
                                   "write `val (x, y) = expr`, then `a = x` and `b = y`";
                        break;
                    case IRON_NODE_CALL:
                    case IRON_NODE_METHOD_CALL:
                        msg = "cannot assign to a call result: an assignment target "
                              "is a variable, a field or an element";
                        break;
                    case IRON_NODE_INT_LIT:
                    case IRON_NODE_FLOAT_LIT:
                    case IRON_NODE_STRING_LIT:
                    case IRON_NODE_INTERP_STRING:
                    case IRON_NODE_BOOL_LIT:
                    case IRON_NODE_NULL_LIT:
                        msg = "cannot assign to a literal: an assignment target is "
                              "a variable, a field or an element";
                        break;
                    case IRON_NODE_SLICE:
                        msg = "cannot assign to a slice: an assignment target is "
                              "a variable, a field or an element";
                        break;
                    default:
                        msg = "cannot assign to an expression: an assignment target "
                              "is a variable, a field or an element";
                        break;
                }
                emit_error(ctx, IRON_ERR_ASSIGN_TARGET, as->target->span, msg, help);
                /* Keep the sub-nodes typed for later passes and the editor. */
                (void)check_expr(ctx, as->target);
                if (as->value) (void)check_expr(ctx, as->value);
                break;
            }

            (void)iterated_collection_changed(ctx, as->target, as->span, "replace");

            /* Strings are immutable: `s[i] = ...` used to pass check and
             * call an undeclared Iron_String_set. */
            if (as->target && as->target->kind == IRON_NODE_INDEX) {
                Iron_IndexExpr *ti = (Iron_IndexExpr *)as->target;
                Iron_Type *tt = check_expr(ctx, ti->object);
                if (tt && tt->kind == IRON_TYPE_SIMD) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, as->target->span,
                               "cannot assign to a SIMD lane", "replace the vector with v.with(i, x)");
                    if (as->value) check_expr(ctx, as->value);
                    break;
                }
                if (tt && tt->kind == IRON_TYPE_STRING) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, as->target->span,
                               "strings are immutable; cannot assign to a character",
                               "build a new string, e.g. with substring() and +");
                    if (as->value) check_expr(ctx, as->value);
                    break;
                }
                /* A View is read-only; a ViewMut writes through to its
                 * source whatever binding holds it (like an unchecked pointer). */
                if (tt && tt->kind == IRON_TYPE_VIEW && !tt->view.is_mut) {
                    emit_error(ctx, IRON_ERR_MUT_CALL_ON_VAL, as->target->span,
                               "cannot assign through a read-only view",
                               "take a writable view with view_mut() (the source must be var)");
                    if (as->value) check_expr(ctx, as->value);
                    break;
                }
            }

            /* Mutability check: use resolved_sym (set by resolver) as authoritative
             * source of is_mutable. Also check type-checker scope as fallback. */
            bool is_immutable = false;
            const char *target_name = NULL;
            Iron_Symbol *target_sym = NULL;  /* Phase 18 PARM-01: captured for sym_kind branch */

            if (as->target && as->target->kind == IRON_NODE_IDENT) {
                Iron_Ident *tid = (Iron_Ident *)as->target;
                target_name = tid->name;

                /* Check type-checker scope first */
                Iron_Symbol *tc_sym = tc_lookup(ctx, target_name);
                if (tc_sym) {
                    is_immutable = !tc_sym->is_mutable;
                    target_sym = tc_sym;
                } else if (tid->resolved_sym) {
                    /* Fall back to resolver's symbol */
                    is_immutable = !tid->resolved_sym->is_mutable;
                    target_sym = tid->resolved_sym;
                }

                /* Phase 84 MUTTIER-03: pure-tier write-to-ident diagnostics.
                 * Distinguish two cases:
                 *   E0241 — target is a mutable top-level `var` (global).
                 *   E0243 — target is a function/method parameter (excluding
                 *           the implicit `self`, which is handled by the
                 *           self.field path in the FIELD_ACCESS branch below).
                 * Globals resolve against ctx->global_scope; params are
                 * IRON_SYM_PARAM in the function scope. Both checks run only
                 * when enclosing method is pure. */
                if (ctx->in_pure_method) {
                    Iron_Symbol *global_sym = ctx->global_scope
                        ? iron_scope_lookup_local(ctx->global_scope, target_name)
                        : NULL;
                    if (global_sym &&
                        global_sym->sym_kind == IRON_SYM_VARIABLE &&
                        global_sym->is_mutable) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot write mutable global '%s' in pure method",
                                 target_name);
                        emit_error(ctx, IRON_ERR_PURE_MUTABLE_GLOBAL,
                                   as->span, msg, NULL);
                    } else if (tc_sym && tc_sym->sym_kind == IRON_SYM_PARAM) {
                        /* `self` is IRON_SYM_VARIABLE in classic form and a
                         * param in receiver form; exclude the ident named
                         * "self" so the self.field path owns that diagnostic. */
                        if (strcmp(target_name, "self") != 0) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "cannot write parameter '%s' in pure method",
                                     target_name);
                            emit_error(ctx, IRON_ERR_PURE_PARAM_WRITE,
                                       as->span, msg, PURE_PARAM_WRITE_HELP);
                        }
                    }
                }
                /* Phase 22 READ-02: readonly method assigning to any parameter.
                 * Mirrors IRON_ERR_PURE_PARAM_WRITE but for the readonly tier.
                 * Guard: Pitfall 1 — !ctx->in_pure_method prevents double-emit when
                 * the enclosing method is pure (in_readonly_method is true for both). */
                if (ctx->in_readonly_method && !ctx->in_pure_method &&
                    tc_sym && tc_sym->sym_kind == IRON_SYM_PARAM &&
                    target_name && strcmp(target_name, "self") != 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot assign to parameter '%s' in readonly method",
                             target_name);
                    emit_error(ctx, IRON_ERR_READONLY_PARAM_MUTATION,
                               as->span, msg,
                               "a readonly method cannot assign to its parameters: work on a local copy, or drop `readonly`");
                }
            }

            /* Phase 80 MUT-03: field-assignment on immutable receiver.
             * When the assignment target is a field-access (or chain of field-accesses
             * like t.inner.field), walk to the root ident and check its resolved_sym's
             * is_mutable flag. If the root is immutable (val-bound, or an immutable
             * receiver binding from Phase 80-01's resolver wiring), reject with E0234.
             *
             * Chain walking: t.inner.field → root ident is `t` (the innermost object
             * that is not itself a field_access). Iron_FieldAccess.object can be
             * another IRON_NODE_FIELD_ACCESS or an IRON_NODE_IDENT (or other expr
             * kinds like method calls — we only fire when the walk terminates at
             * an ident with a resolved_sym; otherwise the broader type system
             * handles it). */
            /* Phase 85 INIT-05: mark the assign target while it's being
             * checked so the FIELD_ACCESS handler can suppress the E0246
             * read-before-assign check on the immediate target node. */
            /* `x = v` on a binding narrowed by a null check: v is checked
             * against the declared T?, and x stays narrowed only when v
             * cannot be null (`cur = cur.next` ends it). `x += v` keeps it. */
            const char *narrowed_name =
                (as->target && as->target->kind == IRON_NODE_IDENT &&
                 (int)as->op == (int)IRON_TOK_ASSIGN)
                    ? ((Iron_Ident *)as->target)->name : NULL;
            Iron_Type *narrowed_to = narrowed_name ? narrowing_get(ctx, narrowed_name) : NULL;
            Iron_Type *declared_t = NULL;
            if (narrowed_to) {
                Iron_Symbol *ds = tc_lookup(ctx, narrowed_name);
                if (!ds) ds = ((Iron_Ident *)as->target)->resolved_sym;
                declared_t = ds ? ds->type : NULL;
                if (declared_t && declared_t->kind == IRON_TYPE_NULLABLE)
                    (void)shdel(ctx->narrowed, narrowed_name);
                else
                    narrowed_to = NULL;   /* an `is T` view: not a null check */
            }
            Iron_Node *prev_assign_target = ctx->cur_assign_target;
            ctx->cur_assign_target = as->target;
            Iron_Type *target_type = check_expr(ctx, as->target);
            ctx->cur_assign_target = prev_assign_target;
            /* The value is read before the assignment: still narrowed. */
            if (narrowed_to) narrowing_set(ctx, narrowed_name, narrowed_to);
            const char *owner = NULL;
            const Iron_Field *field = as->target && as->target->kind == IRON_NODE_FIELD_ACCESS
                ? iron_thread_field((Iron_FieldAccess *)as->target, &owner) : NULL;
            Iron_Type *value_type = check_field_value(ctx, owner, field, &as->value, target_type,
                                                      place_name(as->target));

            if (narrowed_to) {
                if (value_type && value_type->kind != IRON_TYPE_NULLABLE &&
                    value_type->kind != IRON_TYPE_NULL && value_type->kind != IRON_TYPE_ERROR &&
                    types_assignable(narrowed_to, value_type))
                    narrowing_set(ctx, narrowed_name, narrowed_to);
                else
                    narrowing_kill(ctx, narrowed_name);
            }

            /* A field or an element of a parameter (the parameter itself
             * is reported above). */
            if (as->target && (as->target->kind == IRON_NODE_FIELD_ACCESS ||
                               as->target->kind == IRON_NODE_INDEX))
                check_pure_param_write(ctx, as->target, as->span);

            bool is_field_target_immut = false;
            const char *field_root_name = NULL;
            Iron_Symbol *field_root_sym = NULL;  /* Phase 18 PARM-01: captured for sym_kind branch */
            /* A pointer or shared handle identifies storage independently of
             * the binding holding it. Inspect intermediate fields as well. */
            bool through_handle = false;
            if (as->target && as->target->kind == IRON_NODE_FIELD_ACCESS) {
                reject_narrowed_view_write(ctx, as->target, as->span);
                for (Iron_Node *cur = as->target; cur && cur->kind == IRON_NODE_FIELD_ACCESS; ) {
                    cur = ((Iron_FieldAccess *)cur)->object;
                    Iron_Type *type = cur ? ((Iron_ExprNode *)cur)->resolved_type : NULL;
                    if (type && type->kind == IRON_TYPE_NULLABLE) type = type->nullable.inner;
                    if (!type) continue;
                    if (type->kind == IRON_TYPE_RC) through_handle = true;
                    if (type->kind == IRON_TYPE_PTR) {
                        through_handle = true;
                        if (!type->ptr.is_unchecked) {
                            emit_error(ctx, IRON_ERR_MUT_FIELD_IMMUT_RECV, as->span,
                                       "cannot write a field through a read-only pointer",
                                       "pass the owner to a var parameter to change its fields");
                            break;
                        }
                    }
                }
            }
            if (as->target && as->target->kind == IRON_NODE_FIELD_ACCESS) {
                Iron_Node *cur = as->target;
                while (cur && cur->kind == IRON_NODE_FIELD_ACCESS) {
                    cur = ((Iron_FieldAccess *)cur)->object;
                }
                if (cur && cur->kind == IRON_NODE_IDENT) {
                    Iron_Ident *root_id = (Iron_Ident *)cur;
                    if (root_id->resolved_sym) {
                        /* OQ-A lock: skip the immutability gate when the
                         * write goes through a *unchecked T pointer. */
                        is_field_target_immut =
                            !root_id->resolved_sym->is_mutable &&
                            !through_handle;
                        if (!through_handle) {
                            mark_requires_mutable(ctx, (Iron_Node *)root_id);
                        }
                        field_root_name = root_id->name;
                        field_root_sym = root_id->resolved_sym;
                    }
                }
            }

            /* An element write, or a field write inside an element, needs
             * a mutable path to the list or array (#174). */
            if (as->target) {
                Iron_Node *cur = as->target;
                while (cur && cur->kind == IRON_NODE_FIELD_ACCESS)
                    cur = ((Iron_FieldAccess *)cur)->object;
                if (cur && cur->kind == IRON_NODE_INDEX) {
                    Iron_IndexExpr *ix = (Iron_IndexExpr *)cur;
                    Iron_Type *ot = ix->object
                        ? ((Iron_ExprNode *)ix->object)->resolved_type : NULL;
                    if (ot && ot->kind == IRON_TYPE_ARRAY)
                        check_array_mutable(ctx, ix->object, as->span, "modify");
                }
            }

            /* The value of a match arm initializes its binding. */
            if (arm_init) is_immutable = false;
            if (is_immutable) {
                /* Phase 18 PARM-01: when the immutable target is a function
                 * parameter (read-only by default per spec §5.3), redirect
                 * to IRON_ERR_PARM_READ_ONLY=266 with a hint that mentions
                 * the 'var' modifier (Phase 34 LSP-06 quickfix-target).
                 * The else branch preserves the pre-Phase-18 path for
                 * val-local rebinds. Mutually exclusive emit — Pitfall 2
                 * lock asserts COUNT(266)==1 AND COUNT(203)==0 on the
                 * canonical PARM-01 case. */
                if (target_sym && target_sym->sym_kind == IRON_SYM_PARAM) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot mutate read-only parameter '%s'",
                             target_name ? target_name : "");
                    char phelp[256];
                    snprintf(phelp, sizeof(phelp),
                             "parameters are read-only; declare it 'var %s: %s' to change it in the body",
                             target_name ? target_name : "x",
                             target_sym->type ? iron_type_to_string(target_sym->type, ctx->arena) : "T");
                    emit_error(ctx, IRON_ERR_PARM_READ_ONLY, as->span, msg,
                               sym_is_lambda_param(target_sym) ? LAMBDA_PARAM_READ_ONLY_HELP : phelp);
                } else {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot assign to val '%s': a val cannot be reassigned",
                             target_name ? target_name : "");
                    char rhelp[200];
                    snprintf(rhelp, sizeof(rhelp), "declare '%s' with var instead of val",
                             target_name ? target_name : "x");
                    emit_error(ctx, IRON_ERR_VAL_REASSIGN, as->span, msg, rhelp);
                }
            }

            if (is_field_target_immut) {
                /* Phase 18 PARM-01: when the immutable receiver is a
                 * function parameter (rooted at IRON_SYM_PARAM), redirect
                 * to IRON_ERR_PARM_READ_ONLY=266. The else branch preserves
                 * the pre-Phase-18 generic immutable-receiver path
                 * (E0234) for val-local field writes. Mutually exclusive
                 * emit. */
                if (field_root_sym && field_root_sym->sym_kind == IRON_SYM_PARAM &&
                    field_root_name && strcmp(field_root_name, "self") == 0 &&
                    ctx->in_readonly_method) {
                    /* A readonly / pure method writing self: its own tier
                     * error says so (E0238); "add var to the parameter"
                     * does not apply to self. */
                } else if (field_root_sym && field_root_sym->sym_kind == IRON_SYM_PARAM) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot mutate read-only parameter '%s'",
                             field_root_name ? field_root_name : "");
                    char phelp[256];
                    snprintf(phelp, sizeof(phelp),
                             "parameters are read-only; declare it 'var %s: %s' to change it in the body",
                             field_root_name ? field_root_name : "x",
                             field_root_sym->type ? iron_type_to_string(field_root_sym->type, ctx->arena) : "T");
                    emit_error(ctx, IRON_ERR_PARM_READ_ONLY, as->span, msg,
                               sym_is_lambda_param(field_root_sym) ? LAMBDA_PARAM_READ_ONLY_HELP : phelp);
                } else {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot mutate a field of immutable binding '%s'",
                             field_root_name ? field_root_name : "?");
                    char fhelp[256];
                    snprintf(fhelp, sizeof(fhelp), "declare '%s' with var instead of val",
                             field_root_name ? field_root_name : "?");
                    emit_error(ctx, IRON_ERR_MUT_FIELD_IMMUT_RECV, as->span, msg,
                               sym_is_loop_var(field_root_sym) ? LOOP_VAR_MUT_HELP : fhelp);
                    (void)field_root_name;  /* reserved for future hint; silence unused warn */
                }
            }

            /* Phase 84 MUTTIER-02/03: readonly/pure method writing self.field
             * is rejected with E0238 (readonly) or E0244 (pure). Pure gets a
             * distinct code for clearer diagnostic messaging; the branch
             * structure is a single check (ctx->in_readonly_method is true
             * when the caller is readonly OR pure — pure implies readonly
             * for self-writes).
             *
             * Suppressed inside synth accessor bodies so the synth setter
             * `self.field = _v` still lowers to a direct store (belt-and-
             * suspenders: synth setters are not is_readonly/is_pure so this
             * guard is secondary, but keeps the model consistent with the
             * pub-dispatch rewrite below).
             *
             * The target-chain walk mirrors the Phase 80 MUT-03 block above:
             * walk through IRON_NODE_FIELD_ACCESS links to the root ident
             * and require its name == "self". Chained writes like
             * `self.inner.field = v` fire here too — every link in the
             * chain bottoms out at `self`. */
            if (!ctx->in_synth_accessor &&
                ctx->in_readonly_method &&
                as->target && as->target->kind == IRON_NODE_FIELD_ACCESS) {
                Iron_Node *cur = as->target;
                while (cur && cur->kind == IRON_NODE_FIELD_ACCESS) {
                    cur = ((Iron_FieldAccess *)cur)->object;
                }
                if (cur && cur->kind == IRON_NODE_IDENT) {
                    Iron_Ident *root_id = (Iron_Ident *)cur;
                    if (root_id->name && strcmp(root_id->name, "self") == 0) {
                        int code = ctx->in_pure_method
                            ? IRON_ERR_PURE_WRITE_SELF
                            : IRON_ERR_READONLY_WRITE_SELF;
                        const char *tier = ctx->in_pure_method ? "pure" : "readonly";
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot write self.field in %s method", tier);
                        const char *hint_str = ctx->in_pure_method
                            ? NULL
                            : "a readonly method cannot change self: drop `readonly` to let it change fields";
                        emit_error(ctx, code, as->span, msg, hint_str);
                    }
                }
            }

            /* Phase 85 INIT-12 E0248 + definite-assignment state update.
             * Inside an init body, a write to self.<field>:
             *   1. Emits E0248 if the target is a val field that has already
             *      been assigned (field was removed from unassigned_fields
             *      AND the Iron_Field has is_var=false).
             *   2. Removes the field from unassigned_fields so subsequent
             *      reads via FIELD_ACCESS (E0246) and exits (E0247) see it
             *      as assigned on this path.
             * Only fires when the assignment is a DIRECT self.<field>
             * write (not chained like self.inner.field). The chain walk
             * matches the Phase 84 readonly/pure guard above: walk through
             * FIELD_ACCESS links and confirm the innermost FIELD_ACCESS's
             * object is IDENT "self" (no intervening object layers). */
            if (ctx->in_init_method &&
                as->target && as->target->kind == IRON_NODE_FIELD_ACCESS) {
                Iron_FieldAccess *tfa = (Iron_FieldAccess *)as->target;
                if (tfa->object && tfa->object->kind == IRON_NODE_IDENT) {
                    Iron_Ident *rid = (Iron_Ident *)tfa->object;
                    if (rid->name && strcmp(rid->name, "self") == 0 &&
                        tfa->field) {
                        /* Look up whether the field is var or val on the
                         * enclosing ObjectDecl. */
                        bool target_is_val = false;
                        bool field_found = false;
                        if (ctx->current_method_type) {
                            Iron_Symbol *ts = iron_scope_lookup(
                                ctx->global_scope, ctx->current_method_type);
                            if (ts && ts->decl_node &&
                                ts->decl_node->kind == IRON_NODE_OBJECT_DECL) {
                                Iron_ObjectDecl *od = (Iron_ObjectDecl *)ts->decl_node;
                                for (int fi = 0; fi < od->field_count; fi++) {
                                    Iron_Field *ff = (Iron_Field *)od->fields[fi];
                                    if (ff && ff->name &&
                                        strcmp(ff->name, tfa->field) == 0) {
                                        field_found = true;
                                        target_is_val = !ff->is_var;
                                        break;
                                    }
                                }
                            }
                        }
                        if (field_found && target_is_val &&
                            ctx->unassigned_fields &&
                            shget(ctx->unassigned_fields, tfa->field) == 0) {
                            /* Field is a val AND was already removed from
                             * the unassigned set => second assignment. */
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "val field '%s' assigned more than once in init",
                                     tfa->field);
                            emit_error(ctx, IRON_ERR_INIT_VAL_DOUBLE_ASSIGN,
                                       as->span, msg, NULL);
                        }
                        if (ctx->unassigned_fields) {
                            (void)shdel(ctx->unassigned_fields, tfa->field);
                        }
                    }
                }
            }

            /* Phase 17 VAL-03: non-pub val field write OUTSIDE init is a
             * compile error. The pub-val branch below (line ~4011) handles
             * pub fields with IRON_ERR_VAL_REASSIGN=203. This branch covers
             * non-pub val with a dedicated code (IRON_ERR_VAL_FIELD_REASSIGN
             * =265) per CONTEXT.md decision so Phase 34's LSP-06 quickfix
             * can target it independently with the wording "declare field
             * as 'var'".
             *
             * Lexical scope only — methods called from init do NOT
             * transitively count (CONTEXT.md decision). The check matches
             * the chain shape of the in-init double-assign block above:
             * walk to root IDENT, confirm it is `self`, look up the field
             * on the enclosing object via ctx->current_method_type, fire
             * when !is_var && !is_pub. The !is_pub guard makes this branch
             * mutually exclusive with the pub-val branch below — both
             * cannot fire on the same write. */
            if (!ctx->in_synth_accessor &&
                as->target && as->target->kind == IRON_NODE_FIELD_ACCESS) {
                Iron_FieldAccess *tfa = (Iron_FieldAccess *)as->target;
                bool via_self = tfa->object && tfa->object->kind == IRON_NODE_IDENT &&
                                ((Iron_Ident *)tfa->object)->name &&
                                strcmp(((Iron_Ident *)tfa->object)->name, "self") == 0;
                /* The receiver's object type: `self` in a method, or any
                 * other value (`w.id = 3` on a local wrote a val field of a
                 * var binding, #653). An init assigns its own fields. */
                Iron_ObjectDecl *od = NULL;
                if (via_self && ctx->current_method_type) {
                    Iron_Symbol *ts = iron_scope_lookup(ctx->global_scope,
                                                        ctx->current_method_type);
                    if (ts && ts->decl_node && ts->decl_node->kind == IRON_NODE_OBJECT_DECL)
                        od = (Iron_ObjectDecl *)ts->decl_node;
                } else if (tfa->object) {
                    Iron_Type *rt = ((Iron_ExprNode *)tfa->object)->resolved_type;
                    if (rt && rt->kind == IRON_TYPE_RC && rt->rc.inner) rt = rt->rc.inner;
                    if (rt && rt->kind == IRON_TYPE_PTR && rt->ptr.pointee) rt = rt->ptr.pointee;
                    if (rt && rt->kind == IRON_TYPE_OBJECT) od = rt->object.decl;
                }
                bool own_init = via_self && ctx->in_init_method;
                if (od && tfa->field && !own_init &&
                    !generated_val_field_write(ctx, tfa, od)) {
                    for (int fi = 0; fi < od->field_count; fi++) {
                        Iron_Field *ff = (Iron_Field *)od->fields[fi];
                        if (ff && ff->name &&
                            strcmp(ff->name, tfa->field) == 0 &&
                            !ff->is_var && !ff->is_pub) {
                            /* non-pub val field write outside init */
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "cannot reassign 'val' field '%s' "
                                     "after initialization",
                                     tfa->field);
                            emit_error(ctx, IRON_ERR_VAL_FIELD_REASSIGN,
                                       as->span, msg,
                                       "declare field as 'var' to allow "
                                       "reassignment after init");
                            break;
                        }
                    }
                }
            }

            /* Phase 83-02 ACCESS-05: pub-field write dispatch.
             * When the LHS is a direct field-access on an object field marked
             * `pub var`, flag the assign so HIR lowers it as a call to the
             * synthesized set_<field> method. `pub val` rejects the write
             * with IRON_ERR_VAL_REASSIGN — pub val is read-only.
             *
             * Suppressed inside synth accessor bodies — the synth setter's
             * own `self.field = _v` must remain a direct store, otherwise
             * the lowered setter would infinitely call itself.
             *
             * Only the innermost field-access matters (chained field writes
             * like a.b.c = v treat `c` as the target; the earlier chain
             * already went through FIELD_ACCESS typecheck which set
             * is_pub_access on each link). */
            if (!ctx->in_synth_accessor &&
                as->target && as->target->kind == IRON_NODE_FIELD_ACCESS) {
                Iron_FieldAccess *tfa = (Iron_FieldAccess *)as->target;
                /* PROT-01 layout lock: every expression node begins with
                 * {span, kind, resolved_type}; safe to cast. check_expr on
                 * as->target above already resolved tfa->object's type. */
                Iron_Type *obj_ty = tfa->object
                    ? ((Iron_ExprNode *)tfa->object)->resolved_type
                    : NULL;
                if (obj_ty && obj_ty->kind == IRON_TYPE_RC) {
                    obj_ty = obj_ty->rc.inner;
                }
                /* object.decl may be NULL for decl-less builtin object types
                 * (Box/Mutex/... synthesized when the stdlib stub is absent,
                 * e.g. LSP buffer mode) — skip the pub-field scan then. */
                if (obj_ty && obj_ty->kind == IRON_TYPE_OBJECT &&
                    obj_ty->object.decl) {
                    Iron_ObjectDecl *od = obj_ty->object.decl;
                    Iron_Field *mf = NULL;
                    for (int fi = 0; fi < od->field_count; fi++) {
                        Iron_Field *f = (Iron_Field *)od->fields[fi];
                        if (f && f->name && strcmp(f->name, tfa->field) == 0) {
                            mf = f;
                            break;
                        }
                    }
                    bool self_in_init = ctx->in_init_method && tfa->object &&
                        tfa->object->kind == IRON_NODE_IDENT &&
                        ((Iron_Ident *)tfa->object)->name &&
                        strcmp(((Iron_Ident *)tfa->object)->name, "self") == 0;
                    if (mf && mf->is_pub) {
                        if (mf->is_var && self_in_init) {
                            /* An init's `self.f = v` is the field's first
                             * value: a direct store. Through the setter it
                             * destroyed the uninitialized old value (a
                             * list field crashed). */
                        } else if (mf->is_var) {
                            /* pub var: route through synthesized setter. */
                            as->is_pub_setter = !pub_fields_in_place(od);
                        } else if (!(ctx->in_init_method && tfa->object &&
                                     tfa->object->kind == IRON_NODE_IDENT &&
                                     ((Iron_Ident *)tfa->object)->name &&
                                     strcmp(((Iron_Ident *)tfa->object)->name, "self") == 0) &&
                                   !generated_val_field_write(ctx, tfa, od)) {
                            /* pub val: read-only outside init — cannot be
                             * written.  Init bodies are the sole place where
                             * val fields may be populated (Phase 88 E0264
                             * requires this). */
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "cannot assign to pub val field '%s' "
                                     "— use pub var for mutable properties",
                                     tfa->field);
                            emit_error(ctx, IRON_ERR_VAL_REASSIGN,
                                       as->span, msg, NULL);
                        }
                    }
                }
            }

            /* `x <<= k` is `x = x << k`: the count may have any integer
             * type, as for the operator (manual 3.2, 4.3). */
            bool shift_count = (as->op == IRON_TOK_SHL_ASSIGN || as->op == IRON_TOK_SHR_ASSIGN) &&
                               target_type && value_type &&
                               iron_type_is_integer(target_type) && iron_type_is_integer(value_type);
            if (target_type && value_type && !shift_count &&
                target_type->kind != IRON_TYPE_ERROR &&
                value_type->kind  != IRON_TYPE_ERROR &&
                !types_assignable(target_type, value_type) &&
                !is_int_literal_narrowing(target_type, value_type, as->value) &&
            !literal_range_error(ctx, target_type, value_type, as->value)) {
                emit_type_mismatch(ctx, as->span, target_type, value_type);
            }
            /* Narrow literal in assignment (e.g., x = 42 where x: Int32) */
            if (!shift_count && is_int_literal_narrowing(target_type, value_type, as->value)) {
                ((Iron_IntLit *)as->value)->resolved_type = target_type;
            }
            /* A compound assignment applies its operator to the target:
             * arithmetic needs a numeric target (`+=` also joins strings),
             * shifts and bitwise operators an integer one. */
            if (is_compound_assign_op(as->op) && target_type &&
                target_type->kind != IRON_TYPE_ERROR) {
                bool arith = as->op == IRON_TOK_PLUS_ASSIGN || as->op == IRON_TOK_MINUS_ASSIGN ||
                             as->op == IRON_TOK_STAR_ASSIGN || as->op == IRON_TOK_SLASH_ASSIGN;
                bool ok = arith ? (iron_type_is_numeric(target_type) ||
                                   (as->op == IRON_TOK_PLUS_ASSIGN &&
                                    target_type->kind == IRON_TYPE_STRING))
                                : iron_type_is_integer(target_type);
                if (!ok) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "compound assignment operator cannot be applied to '%s'",
                             iron_type_to_string(target_type, ctx->arena));
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, as->span, msg,
                               arith ? "arithmetic compound assignment needs a numeric target; `+=` also joins strings"
                                     : "bitwise and shift compound assignment need an integer target");
                }
            }
            /* Compound assignment overflow detection */
            if (is_compound_assign_op(as->op) && target_type &&
                target_type->kind != IRON_TYPE_ERROR &&
                is_narrow_integer(target_type)) {
                /* Check if RHS is a constant that fits the narrow target */
                bool suppress = false;
                if (as->value->kind == IRON_NODE_INT_LIT) {
                    Iron_IntLit *lit = (Iron_IntLit *)as->value;
                    errno = 0;
                    int64_t val = strtoll(lit->value, NULL, 10);
                    if (errno != ERANGE && value_fits_type(val, target_type)) {
                        suppress = true;  /* constant fits -- no warning */
                    }
                }
                if (!suppress) {
                    char msg[256];
                    const char *tgt_s = iron_type_to_string(target_type, ctx->arena);
                    snprintf(msg, sizeof(msg),
                             "compound assignment on narrow type '%s' may overflow",
                             tgt_s);
                    emit_warning(ctx, IRON_WARN_POSSIBLE_OVERFLOW, as->span,
                                 msg, "consider using a wider type or checking bounds");
                }
            }
            break;
        }

        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
            reject_type_as_value(ctx, rs->value);
            Iron_Type *ret_type = NULL;

            /* A deferred body runs while its scope exits, possibly on a
             * return already under way; returning from it would leave the
             * scope again, and lowering it recursed without end. */
            if (ctx->defer_depth > 0) {
                emit_error(ctx, IRON_ERR_RETURN_IN_DEFER, node->span,
                           "'return' inside a defer body",
                           "a defer body runs while its scope exits and cannot "
                           "leave it; move the return out of the defer");
            }

            if (ctx->return_target == RETURN_FROM_ITERATION) {
                if (rs->value) {
                    check_expr(ctx, rs->value);
                    emit_error(ctx, IRON_ERR_RETURN_TYPE, rs->span,
                               "a parallel iteration cannot return a value",
                               "use a bare return to finish this iteration");
                }
                break;
            }

            if (rs->value) {
                /* `return f()` in a function that returns nothing is E0215
                 * below, whatever f returns. */
                if (!ctx->current_return_type) ctx->stmt_expr = rs->value;
                ret_type = check_expected(ctx, &rs->value, ctx->current_return_type, "the result", false);
            } else {
                ret_type = iron_type_make_primitive(IRON_TYPE_VOID);
            }

            /* Phase 20 PTR-10 (Plan 20-02a): compile-time stack-escape
             * detection. `return &local` where `local` is a stack-resident
             * binding (val/var inside a function body) emits E0271 — the
             * pointer would dangle past the frame's return. Indirect
             * escapes (closures, structures, function-pointer storage)
             * remain caught at runtime by the iron_check_stack_pointer_gen
             * panic in Plan 20-02b. */
            if (rs->value && rs->value->kind == IRON_NODE_UNARY) {
                Iron_UnaryExpr *ue_ret = (Iron_UnaryExpr *)rs->value;
                if (ue_ret->op == IRON_OP_IMPLICIT_ADDRESS && ret_type->kind != IRON_TYPE_ERROR) {
                    Iron_Symbol *root_sym =
                        iron_walk_to_root_binding(ue_ret->operand);
                    /* A global is static storage, and a place reached
                     * through a pointer or rc binding is not this frame's. */
                    bool root_global = root_sym && ctx->global_scope &&
                        root_sym->name &&
                        iron_scope_lookup(ctx->global_scope, root_sym->name) == root_sym;
                    bool root_indirect = root_sym && root_sym->type &&
                        (root_sym->type->kind == IRON_TYPE_PTR ||
                         root_sym->type->kind == IRON_TYPE_RC);
                    /* The receiver of a mutating method is the caller's
                     * storage, and a pointer into it carries the receiver's
                     * lifetime (manual 6.4, #542). A readonly method's self
                     * is a copy, and init, drop and copy run on temporaries. */
                    bool root_mut_self = root_sym && root_sym->name &&
                        strcmp(root_sym->name, "self") == 0 &&
                        root_sym->sym_kind == IRON_SYM_PARAM &&
                        ctx->current_method_type && !ctx->in_readonly_method &&
                        !ctx->in_init_method && !ctx->in_drop_method && !ctx->in_copy_method;
                    bool root_var_param = root_sym && root_sym->sym_kind == IRON_SYM_PARAM &&
                        root_sym->decl_node && root_sym->decl_node->kind == IRON_NODE_PARAM &&
                        ((Iron_Param *)root_sym->decl_node)->is_var;
                    if (root_sym && sym_is_stack_local(root_sym) && !root_var_param && !root_global &&
                        !root_indirect && !root_mut_self) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "cannot return reference to stack-local "
                                 "variable '%s'; the binding does not "
                                 "outlive the current function frame",
                                 root_sym->name ? root_sym->name : "?");
                        emit_error(ctx, IRON_ERR_PTR_ESCAPE_STACK_REF,
                                   ue_ret->span, msg,
                                   ue_ret->address_reason);
                    }
                }
            }

            if (rs->value && !ctx->current_return_type && ctx->return_target != RETURN_TO_SPAWN &&
                !ctx->in_init_method && !ctx->in_drop_method) {
                emit_error(ctx, IRON_ERR_RETURN_TYPE, rs->span,
                           "function with no return type cannot return a value",
                           "declare a return type with `-> T`, or use bare `return`");
            }

            /* Phase 24 (Plan 24-02, CONTEXT Area 5): drop body must not return
             * early — E0288. Check fires BEFORE init checks so a return in a
             * drop body emits one diagnostic, not two. */
            if (ctx->in_drop_method) {
                emit_error(ctx, IRON_ERR_DROP_NO_EARLY_RETURN, rs->span,
                           "drop body must not return early; let scope exit flow naturally",
                           "a drop body always runs to its end: wrap the rest of it in an if instead of returning");
            }

            /* Phase 85 INIT-10/11: inside an init body,
             *   E0252 fires when `return <expr>` carries a value (init is a
             *   void-returning constructor; parser already blocks a declared
             *   return type, this blocks value-carrying returns in the body);
             *   E0250 fires when the return is reached with any field still
             *   in unassigned_fields (early-return before full assignment),
             *   regardless of whether the return carries a value. */
            if (ctx->in_init_method) {
                if (rs->value) {
                    emit_error(ctx, IRON_ERR_INIT_RETURN_VALUE, rs->span,
                               "init cannot return a value", NULL);
                }
                if (ctx->unassigned_fields &&
                    shlen(ctx->unassigned_fields) > 0) {
                    const char *first = ctx->unassigned_fields[0].key;
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "init cannot return before field '%s' is assigned on this path",
                             first ? first : "?");
                    emit_error(ctx, IRON_ERR_INIT_EARLY_RETURN, rs->span, msg, NULL);
                }
            }

            /* Phase 24 DROP-08 (Plan 24-02): nocopy type returned by value — E0286.
             * Site (c): IRON_NODE_RETURN. Only fires when the return expr is an IDENT
             * (copying an existing binding). Construction/call-returns are moves. */
            if (ret_type && ret_type->kind == IRON_TYPE_OBJECT &&
                ret_type->object.decl && ret_type->object.decl->is_nocopy &&
                ctx->current_return_type && ctx->current_return_type->kind == IRON_TYPE_OBJECT &&
                rs->value && rs->value->kind == IRON_NODE_IDENT && !iron_lent_parameter(rs->value)) {
                iron_report_nocopy(ctx->diags, ctx->arena, rs->value, rs->value->span, true, ret_type,
                                   "return", "return a fresh value, or return a shared reference to share ownership");
            }

            if (ctx->current_return_type && ret_type) {
                if (ret_type->kind != IRON_TYPE_ERROR &&
                    ctx->current_return_type->kind != IRON_TYPE_ERROR) {

                    /* If returning a nullable type where non-nullable expected: E0204 */
                    if (ret_type->kind == IRON_TYPE_NULLABLE &&
                        ctx->current_return_type->kind != IRON_TYPE_NULLABLE) {
                        emit_error(ctx, IRON_ERR_NULLABLE_ACCESS, rs->span,
                                   "cannot return nullable value without null check",
                                   "Check for null before returning");
                    } else if (!types_assignable(ctx->current_return_type, ret_type) &&
                               !is_int_literal_narrowing(ctx->current_return_type, ret_type, rs->value) &&
            !literal_range_error(ctx, ctx->current_return_type, ret_type, rs->value)) {
                        /* Phase 25 PTR-03 (Plan 25-01): specialize to E0289
                         * IRON_ERR_PTR_REGIME_MISMATCH when both types are
                         * IRON_TYPE_PTR with differing is_unchecked (regime
                         * mismatch at return site). RESEARCH Pitfall 2: third
                         * site of the three-site coverage (val/var-decl +
                         * call-arg + return). */
                        if (ctx->current_return_type->kind == IRON_TYPE_PTR &&
                            ret_type->kind == IRON_TYPE_PTR &&
                            ctx->current_return_type->ptr.is_unchecked != ret_type->ptr.is_unchecked) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "return type regime mismatch: function returns '%s', got '%s'; "
                                     "checked and unchecked pointer regimes are disjoint",
                                     iron_type_to_string(ctx->current_return_type, ctx->arena),
                                     iron_type_to_string(ret_type, ctx->arena));
                            emit_error(ctx, IRON_ERR_PTR_REGIME_MISMATCH, rs->span, msg,
                                       "checked (*T) and unchecked (*unchecked T) pointers do not convert into each other; get an *unchecked T from Box.unwrap()");
                        } else {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "return type mismatch: function returns '%s', got '%s'",
                                     iron_type_to_string(ctx->current_return_type, ctx->arena),
                                     iron_type_to_string(ret_type, ctx->arena));
                            /* The same conversion help as an argument or a
                             * binding (`return n` from `-> String`). */
                            emit_error(ctx, IRON_ERR_RETURN_TYPE, rs->span, msg,
                                       conversion_hint(ctx, ctx->current_return_type, ret_type));
                        }
                    }
                    /* Narrow literal in return (e.g., return 42 in Int32 func) */
                    if (is_int_literal_narrowing(ctx->current_return_type, ret_type, rs->value)) {
                        /* PROT-04 rewrite (rank 11b, AUDIT-01 post-merge): the
                         * is_int_literal_narrowing predicate has already confirmed
                         * rs->value->kind == IRON_NODE_INT_LIT, but leaves no
                         * structural proof. Assert the invariant explicitly so a
                         * future predicate bug aborts in Debug rather than
                         * silently writing to a foreign node layout. */
                        /* A constant expression narrows too (`return -5`,
                         * `return 2 + 3`, manual 1.4): retype it down to its
                         * literals. Asserting a bare literal stopped debug
                         * builds with an internal error. */
                        retype_int_constant(rs->value, ctx->current_return_type, 0);
                    }
                }
            }
            break;
        }

        case IRON_NODE_IF: {
            /* Narrowing: each branch sees what its condition proves (a null
             * check or a type test, through `not`, `and` and `or`), later
             * branches of the chain see what the earlier conditions ruled
             * out, and the code after the if sees what an early exit left
             * behind. */
            Iron_IfStmt *is_s = (Iron_IfStmt *)node;
            if (is_s->is_comptime) break;
            int n_conds = 1 + is_s->elif_count;
            Iron_Node **conds = (Iron_Node **)iron_arena_alloc(
                ctx->arena, (size_t)n_conds * sizeof(Iron_Node *), _Alignof(Iron_Node *));
            Iron_Node **bodies = (Iron_Node **)iron_arena_alloc(
                ctx->arena, (size_t)n_conds * sizeof(Iron_Node *), _Alignof(Iron_Node *));
            if (!conds || !bodies) iron_oom_abort("typecheck.c:IF branches");
            conds[0] = is_s->condition;
            bodies[0] = is_s->body;
            for (int i = 0; i < is_s->elif_count; i++) {
                conds[1 + i] = is_s->elif_conds[i];
                bodies[1 + i] = is_s->elif_bodies[i];
            }

            /* Phase 85 INIT-04/06: inside an init body, the definite-
             * assignment analysis unions unassigned_fields across every
             * branch: a field is unassigned on the merged path if it is
             * unassigned on ANY branch. Without an else the implicit
             * "no writes" branch keeps the pre-branch set. */
            bool track_init = ctx->in_init_method && ctx->unassigned_fields;
            InitUnassignedEntry *pre = NULL;
            InitUnassignedEntry **post = NULL;
            int branch_idx = 0;
            if (track_init) {
                init_unassigned_clone(&pre, ctx->unassigned_fields);
                post = (InitUnassignedEntry **)iron_arena_alloc(
                    ctx->arena, (size_t)(n_conds + 1) * sizeof(InitUnassignedEntry *),
                    _Alignof(InitUnassignedEntry *));
                if (!post) iron_oom_abort("typecheck.c:IF init branch-merge post");
            }

            NarrowEntry *chain_saved = narrowing_copy(ctx);
            int if_kill_mark = narrowing_mark(ctx);
            for (int i = 0; i < n_conds; i++) {
                Iron_Type *cond_type = check_expr(ctx, conds[i]);
                check_bool_condition(ctx, cond_type, conds[i] ? conds[i]->span : is_s->span,
                                     i == 0 ? "if condition must be Bool" : "elif condition must be Bool");
                if (track_init) {
                    shfree(ctx->unassigned_fields);
                    init_unassigned_clone(&ctx->unassigned_fields, pre);
                }
                NarrowEntry *saved = narrowing_copy(ctx);
                narrow_for_cond(ctx, conds[i], true);
                if (bodies[i]) check_stmt(ctx, bodies[i]);
                shfree(ctx->narrowed);
                ctx->narrowed = saved;
                narrowing_reapply_kills(ctx, if_kill_mark);
                if (track_init) {
                    post[branch_idx++] = ctx->unassigned_fields;
                    ctx->unassigned_fields = NULL;
                }
                /* The rest of the chain runs only when this condition is false. */
                narrow_for_cond(ctx, conds[i], false);
            }
            if (track_init) {
                init_unassigned_clone(&ctx->unassigned_fields, pre);
            }
            if (is_s->else_body) check_stmt(ctx, is_s->else_body);
            if (track_init) {
                /* Without an else, ctx->unassigned_fields is the clone of pre
                 * made above: the implicit fall-through branch. */
                post[branch_idx++] = ctx->unassigned_fields;
                ctx->unassigned_fields = NULL;
                InitUnassignedEntry *merged = NULL;
                sh_new_strdup(merged);
                for (int b = 0; b < branch_idx; b++) {
                    if (!post[b]) continue;
                    for (ptrdiff_t k = 0; k < shlen(post[b]); k++) {
                        if (shget(merged, post[b][k].key) == 0) {
                            shput(merged, post[b][k].key, 1);
                        }
                    }
                    shfree(post[b]);
                }
                shfree(pre);
                ctx->unassigned_fields = merged;
            }
            shfree(ctx->narrowed);
            ctx->narrowed = chain_saved;
            narrowing_reapply_kills(ctx, if_kill_mark);

            /* Early exits: when every branch but the else always returns, the
             * code after the if runs only when every condition was false; when
             * only the then branch falls through, only when it was true. */
            bool all_exit = true;
            for (int i = 0; i < n_conds; i++) {
                if (!stmt_always_exits(bodies[i])) { all_exit = false; break; }
            }
            if (all_exit) {
                if (!is_s->else_body || !stmt_always_exits(is_s->else_body)) {
                    for (int i = 0; i < n_conds; i++) narrow_for_cond(ctx, conds[i], false);
                }
            } else if (n_conds == 1 && is_s->else_body &&
                       stmt_always_exits(is_s->else_body)) {
                narrow_for_cond(ctx, conds[0], true);
            }
            /* A branch that assigned a binding may have nulled it. */
            narrowing_reapply_kills(ctx, if_kill_mark);
            break;
        }

        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            Iron_Type *cond_type = check_expr(ctx, ws->condition);
            check_bool_condition(ctx, cond_type, ws->span, "while condition must be Bool");
            /* Phase 85 INIT-04/06: while bodies may execute zero times, so
             * writes inside the body do NOT remove fields from the outer
             * unassigned set. Snapshot the set, traverse the body (so E0246
             * / E0248 / E0249 / E0250 / E0252 still fire inside), then
             * restore the pre-loop snapshot. */
            bool saved_par = ctx->loop_is_parallel;
            ctx->loop_depth++;
            ctx->loop_is_parallel = false;
            /* `while cur != null { ... cur = cur.next }`: the body runs with
             * the condition true, so it narrows; a binding the body assigns
             * is narrowed only through the condition (it may be null from
             * the previous iteration otherwise). */
            NarrowEntry *loop_saved = narrowing_copy(ctx);
            int loop_kill_mark = narrowing_mark(ctx);
            narrowing_kill_assigned_in(ctx, ws->body);
            narrow_for_cond(ctx, ws->condition, true);
            if (ctx->in_init_method && ctx->unassigned_fields) {
                InitUnassignedEntry *pre = NULL;
                init_unassigned_clone(&pre, ctx->unassigned_fields);
                if (ws->body) check_stmt(ctx, ws->body);
                shfree(ctx->unassigned_fields);
                ctx->unassigned_fields = pre;
            } else {
                if (ws->body) check_stmt(ctx, ws->body);
            }
            shfree(ctx->narrowed);
            ctx->narrowed = loop_saved;
            narrowing_reapply_kills(ctx, loop_kill_mark);
            ctx->loop_depth--;
            ctx->loop_is_parallel = saved_par;
            break;
        }

        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE: {
            const char *word = node->kind == IRON_NODE_BREAK ? "break" : "continue";
            char msg[160];
            if (ctx->loop_depth == 0) {
                snprintf(msg, sizeof(msg), "'%s' outside a loop", word);
                emit_error(ctx, IRON_ERR_LOOP_JUMP_OUTSIDE, node->span, msg,
                           "break and continue apply to the innermost while or for "
                           "of the same function body (not a lambda, defer or spawn inside it)");
            } else if (ctx->loop_is_parallel) {
                snprintf(msg, sizeof(msg), "'%s' in a parallel for", word);
                emit_error(ctx, IRON_ERR_LOOP_JUMP_OUTSIDE, node->span, msg,
                           "the iterations of a parallel for run independently; "
                           "use return to end this iteration's work");
            }
            break;
        }

        case IRON_NODE_IN_ARENA: {  /* Phase 28 ARENA-02/08 (Plan 28-03) */
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)node;
            /* Type-check the arena expression; it should be an Arena value
             * (declared in arena.iron). We don't hard-reject non-Arena types
             * here (Plan 04 lowering will rely on the resolved type) but a
             * type-mismatch surfaces naturally if it is used as an arena. */
            if (ia->arena_expr) (void)check_expr(ctx, ia->arena_expr);
            /* ARENA-08: bump the lexical in-arena depth across the body so any
             * `rc`/`weak rc` allocation textually inside emits E0301. The body
             * is an IRON_NODE_BLOCK that establishes its own scope. */
            ctx->in_arena_block_depth++;
            if (ia->body) check_stmt(ctx, ia->body);
            ctx->in_arena_block_depth--;
            break;
        }

        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->is_comptime) break;
            int errs_before = ctx->diags->error_count;
            Iron_Node *saved_for_iterable = ctx->for_iterable;
            ctx->for_iterable = fs->iterable;  /* the unwrap checks it too */
            rc_list_unwrap_expr(ctx, &fs->iterable);
            ctx->for_iterable = fs->iterable;
            Iron_Type *iter_t = check_expr(ctx, fs->iterable);
            if (fs->is_parallel) check_pool(ctx, fs->pool_expr);
            /* The chunked parallel loop runs over indices, so a list is
             * iterated as `for i in range(len(xs)) parallel { val x = xs[i]
             * ... }`; the list is then captured like any other binding the
             * body reads. Lowering it as a range used the list as the
             * iteration count and the index as the element. */
            if (fs->is_parallel && iter_t && iter_t->kind == IRON_TYPE_ARRAY &&
                !fs->var_name2 && fs->body && fs->body->kind == IRON_NODE_BLOCK) {
                if (fs->iterable->kind != IRON_NODE_IDENT) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span,
                               "parallel for over a list needs the list in a binding",
                               "bind it first: `val xs = ...`, then `for x in xs parallel`");
                } else {
                    static int pfor_index_counter = 0;
                    Iron_Ident *src = (Iron_Ident *)fs->iterable;
                    Iron_Span sp = fs->iterable->span;
                    char buf[32];
                    snprintf(buf, sizeof(buf), "__pfor_i%d", pfor_index_counter++);
                    const char *idx_name = iron_arena_strdup(ctx->arena, buf, strlen(buf));
                    Iron_Ident *idx = ARENA_ALLOC(ctx->arena, Iron_Ident);
                    Iron_Ident *idx2 = ARENA_ALLOC(ctx->arena, Iron_Ident);
                    Iron_Ident *src2 = ARENA_ALLOC(ctx->arena, Iron_Ident);
                    Iron_Ident *len_id = ARENA_ALLOC(ctx->arena, Iron_Ident);
                    Iron_Ident *range_id = ARENA_ALLOC(ctx->arena, Iron_Ident);
                    Iron_CallExpr *len_call = ARENA_ALLOC(ctx->arena, Iron_CallExpr);
                    Iron_CallExpr *range_call = ARENA_ALLOC(ctx->arena, Iron_CallExpr);
                    Iron_IndexExpr *elem = ARENA_ALLOC(ctx->arena, Iron_IndexExpr);
                    Iron_ValDecl *bind = ARENA_ALLOC(ctx->arena, Iron_ValDecl);
                    Iron_Node **len_args = iron_arena_arr_new(ctx->arena, 1,
                                                              sizeof(Iron_Node *));
                    Iron_Node **range_args = iron_arena_arr_new(ctx->arena, 1,
                                                                sizeof(Iron_Node *));
                    Iron_Block *body = (Iron_Block *)fs->body;
                    Iron_Node **stmts = iron_arena_arr_new(
                        ctx->arena, (size_t)(body->stmt_count + 1), sizeof(Iron_Node *));
                    if (!idx_name || !idx || !idx2 || !src2 || !len_id || !range_id ||
                        !len_call || !range_call || !elem || !bind || !len_args ||
                        !range_args || !stmts)
                        iron_oom_abort("typecheck.c:parallel for over a list");
                    memset(idx, 0, sizeof *idx);
                    idx->kind = IRON_NODE_IDENT; idx->span = sp; idx->name = idx_name;
                    *idx2 = *idx;
                    *src2 = *src;
                    memset(len_id, 0, sizeof *len_id);
                    len_id->kind = IRON_NODE_IDENT; len_id->span = sp; len_id->name = "len";
                    *range_id = *len_id; range_id->name = "range";
                    len_args[0] = (Iron_Node *)src2;
                    memset(len_call, 0, sizeof *len_call);
                    len_call->kind = IRON_NODE_CALL; len_call->span = sp;
                    len_call->callee = (Iron_Node *)len_id;
                    len_call->args = len_args; len_call->arg_count = 1;
                    range_args[0] = (Iron_Node *)len_call;
                    *range_call = *len_call;
                    range_call->callee = (Iron_Node *)range_id;
                    range_call->args = range_args;
                    memset(elem, 0, sizeof *elem);
                    elem->kind = IRON_NODE_INDEX; elem->span = sp;
                    elem->object = (Iron_Node *)src; elem->index = (Iron_Node *)idx2;
                    memset(bind, 0, sizeof *bind);
                    bind->kind = IRON_NODE_VAL_DECL; bind->span = fs->span;
                    bind->name = fs->var_name; bind->init = (Iron_Node *)elem;
                    stmts[0] = (Iron_Node *)bind;
                    for (int si = 0; si < body->stmt_count; si++) stmts[si + 1] = body->stmts[si];
                    body->stmts = stmts;
                    body->stmt_count++;
                    fs->var_name = idx_name;
                    fs->iterable = (Iron_Node *)range_call;
                    ctx->for_iterable = fs->iterable;
                    iter_t = check_expr(ctx, fs->iterable);
                }
            }
            ctx->for_iterable = saved_for_iterable;
            tc_push_scope(ctx, IRON_SCOPE_BLOCK);
            /* Define loop variable with appropriate type.
             * For array iteration (for x in arr) the loop var has elem type.
             * For integer bound (for i in n) the loop var is Int. */
            Iron_Type *loop_var_type = iron_type_make_primitive(IRON_TYPE_INT);
            Iron_Type *loop_var2_type = NULL;
            /* `for (k, v) in shared` through an rc handle iterates the table. */
            Iron_Type *hash_t = (iter_t && iter_t->kind == IRON_TYPE_RC && iter_t->rc.inner)
                                ? iter_t->rc.inner : iter_t;
            char hk = hash_container_kind(hash_t);
            if (hk == 'M') {
                /* for (k, v) in m: both are read-only views of an entry. */
                if (!fs->var_name2) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->span,
                               "a map is iterated with two variables",
                               "write `for (key, value) in m`, or iterate m.keys() / m.values()");
                }
                loop_var_type = hash_t->object.elem;
                loop_var2_type = hash_t->object.elem2;
            } else if (hk == 'S') {
                loop_var_type = hash_t->object.elem;
            } else if (fs->var_name2) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->span,
                           "only a Map is iterated with two variables",
                           "write `for x in xs`");
            }
            bool block_iter = fs->iterable && fs->iterable->kind == IRON_NODE_METHOD_CALL &&
                ((Iron_MethodCallExpr *)fs->iterable)->intrinsic == IRON_INTR_VIEW_BLOCKS;
            if (block_iter) {
                loop_var_type = iter_t;
                if (fs->is_parallel)
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span,
                               "parallel for cannot iterate SIMD blocks", NULL);
            }
            /* The loop visits a fresh list of copies of the keys (a set's
             * items): a nocopy key cannot be copied (#1313). A map's value
             * is lent to the loop like a list element. */
            if (hk && fs->iterable) {
                const Iron_Type *knc = iron_type_held_nocopy_part(hash_t->object.elem);
                if (knc)
                    iron_report_nocopy(ctx->diags, ctx->arena, fs->iterable, fs->iterable->span,
                                       false, knc, "iterating it",
                                       "store shared references as keys to read them out of the table");
                else if (iron_type_holds_interface(hash_t->object.elem))
                    emit_error(ctx, IRON_ERR_LIST_IMPLICIT_COPY, fs->iterable->span,
                               "iterating this table would implicitly copy its interface keys",
                               hk == 'M' ? "iterate m.keys() to request a snapshot, then use m.get(k.copy())"
                                         : "iterate s.values() to request a snapshot of the set");
            }
            if (hk && fs->is_parallel) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span,
                           "parallel for cannot iterate a Map or Set",
                           "iterate m.keys() or a range instead");
            }
            if (iter_t && iter_t->kind == IRON_TYPE_ARRAY) {
                loop_var_type = iter_t->array.elem;
            } else if (iter_t && iter_t->kind == IRON_TYPE_VIEW) {
                loop_var_type = iter_t->view.elem;
                if (fs->is_parallel) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span,
                               "parallel for cannot iterate a view",
                               "iterate range(v.len()) instead");
                }
            } else if (iter_t && iter_t->kind == IRON_TYPE_STRING) {
                /* for c in s: each character, as a String */
                loop_var_type = iter_t;
                if (fs->is_parallel) {
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span,
                               "parallel for cannot iterate a String",
                               "iterate s.chars() or a range instead");
                }
            }
            /* A list, string, Map or Set, or range(n). Anything else was
             * accepted, the loop variable typed Int, and the C failed
             * (`for a in f` over a function read f.count). A bare integer
             * (`for i in 10`, the v3 form) counted like range(10); it is
             * written range(10) now, so that a for loop only ever walks an
             * iterable. */
            bool is_range_call = fs->iterable && fs->iterable->kind == IRON_NODE_CALL &&
                ((Iron_CallExpr *)fs->iterable)->callee &&
                ((Iron_CallExpr *)fs->iterable)->callee->kind == IRON_NODE_IDENT &&
                ((Iron_Ident *)((Iron_CallExpr *)fs->iterable)->callee)->name &&
                strcmp(((Iron_Ident *)((Iron_CallExpr *)fs->iterable)->callee)->name, "range") == 0;
            if (iter_t && iron_type_is_integer(iter_t) && !is_range_call) {
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span,
                           "a for loop does not iterate over an integer",
                           "count with range: `for i in range(n)` goes from 0 to n - 1");
            } else if (iter_t && iter_t->kind != IRON_TYPE_ERROR && !hk && !block_iter &&
                iter_t->kind != IRON_TYPE_ARRAY && iter_t->kind != IRON_TYPE_STRING &&
                iter_t->kind != IRON_TYPE_VIEW && !iron_type_is_integer(iter_t)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "cannot iterate over a value of type '%s'",
                         iron_type_to_string(iter_t, ctx->arena));
                emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fs->iterable->span, msg,
                           iter_t->kind == IRON_TYPE_NULLABLE
                               ? "check it for null first: `if xs != null { for x in xs { ... } }`"
                               : "a for loop iterates a list, a String, a Map or Set, or range(n)");
                loop_var_type = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            /* `for x in [Mb.No]`: the loop variable would take an element
             * type nothing decided (#1208). */
            if (type_has_hole(loop_var_type) && ctx->diags->error_count == errs_before) {
                char msg[256];
                snprintf(msg, sizeof(msg), "cannot infer the type of '%s'",
                         fs->var_name ? fs->var_name : "the loop variable");
                emit_error(ctx, IRON_ERR_EMPTY_LITERAL_NO_TYPE, fs->iterable->span, msg,
                           "the elements have no type of their own: bind the list with "
                           "a type first, e.g. `val xs: [T] = ...`, and iterate xs");
                loop_var_type = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            tc_define(ctx, fs->var_name, IRON_SYM_VARIABLE, (Iron_Node *)fs, fs->span,
                      true, loop_var_type);
            if (fs->var_name2)
                tc_define(ctx, fs->var_name2, IRON_SYM_VARIABLE, (Iron_Node *)fs, fs->span,
                          true, loop_var2_type ? loop_var2_type
                                               : iron_type_make_primitive(IRON_TYPE_ERROR));
            /* Phase 85 INIT-04/06: for bodies may execute zero times (empty
             * iterable). Mirror the while-loop snapshot/restore so self.field
             * writes inside the body do not count toward "always assigned". */
            bool saved_par = ctx->loop_is_parallel;
            ctx->loop_depth++;
            ctx->loop_is_parallel = fs->is_parallel;
            unsigned saved_target = ctx->target_features;
            int saved_defer = ctx->defer_depth;
            ReturnTarget saved_return_target = ctx->return_target;
            if (fs->is_parallel) {
                ctx->target_features = 0;
                ctx->defer_depth = 0;
                ctx->return_target = RETURN_FROM_ITERATION;
            }
            /* A binding the body assigns may be null on the next pass. */
            narrowing_kill_assigned_in(ctx, fs->body);
            /* The growable list this loop reads in place (#734). */
            bool iter_pushed = false;
            bool lends_entries = hk == 'M' && iron_type_map_value_lends(hash_t->object.elem2);
            bool lends_list = iter_t && iter_t->kind == IRON_TYPE_ARRAY &&
                              iter_t->array.size < 0 && !iter_t->array.is_bounded;
            if (!fs->is_parallel && (lends_list || lends_entries) && fs->iterable &&
                fs->iterable->kind == IRON_NODE_IDENT &&
                ((Iron_Ident *)fs->iterable)->resolved_sym && ctx->iterable_count < 16) {
                ctx->iterables[ctx->iterable_count].symbol = ((Iron_Ident *)fs->iterable)->resolved_sym;
                ctx->iterables[ctx->iterable_count++].is_map = lends_entries;
                iter_pushed = true;
            }
            if (ctx->in_init_method && ctx->unassigned_fields) {
                InitUnassignedEntry *pre = NULL;
                init_unassigned_clone(&pre, ctx->unassigned_fields);
                if (fs->body) check_stmt(ctx, fs->body);
                shfree(ctx->unassigned_fields);
                ctx->unassigned_fields = pre;
            } else {
                if (fs->body) check_stmt(ctx, fs->body);
            }
            ctx->target_features = saved_target;
            ctx->defer_depth = saved_defer;
            ctx->return_target = saved_return_target;
            if (iter_pushed) ctx->iterable_count--;
            ctx->loop_depth--;
            ctx->loop_is_parallel = saved_par;
            tc_pop_scope(ctx);
            break;
        }

        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            if (ms->is_comptime) break;
            Iron_Type *subject_type = check_expr(ctx, ms->subject);
            /* A subject with no complete type of its own (`match Mb.No`,
             * an `Mb[<null>]`) is E0229, as an unannotated binding of it
             * is (#1208): the bindings of an arm (`Mb.So(v)`) would take
             * the template's `T` (#1260). */
            if (subject_type && subject_type->kind == IRON_TYPE_ENUM &&
                type_has_hole(subject_type)) {
                const char *en = subject_type->enu.decl && subject_type->enu.decl->name
                                     ? subject_type->enu.decl->name : "E";
                char help[320];
                snprintf(help, sizeof(help),
                         "the value has no type of its own (a variant without payload): "
                         "bind it with a type first, e.g. `val m: %s[T] = ...`, then `match m`",
                         en);
                emit_error(ctx, IRON_ERR_EMPTY_LITERAL_NO_TYPE, ms->subject->span,
                           "cannot infer the type of the matched value",
                           iron_arena_strdup(ctx->arena, help, strlen(help)));
                subject_type = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
            /* v4 hole-closure (E0323): HIR->LIR lowers `match` to a C
             * `switch`, which only implements integer-literal patterns and
             * enum-variant patterns. Any other subject type miscompiles
             * silently (Bool: every non-integer pattern collapses into the
             * default arm, so the wrong arm runs; String/Float/object:
             * invalid C is emitted). Reject non-integer, non-enum subjects
             * here with a clean diagnostic. NULL / ERROR subject types are
             * skipped to avoid cascading on already-diagnosed code. */
            /* A nullable interface subject matches its implementors too;
             * null goes to the else arm, which is then required. */
            bool subject_nullable = subject_type && subject_type->kind == IRON_TYPE_NULLABLE &&
                                    subject_type->nullable.inner &&
                                    subject_type->nullable.inner->kind == IRON_TYPE_INTERFACE;
            if (subject_nullable) subject_type = subject_type->nullable.inner;
            bool type_match = subject_type && subject_type->kind == IRON_TYPE_INTERFACE &&
                              subject_type->interface.decl;
            if (subject_type &&
                subject_type->kind != IRON_TYPE_ERROR &&
                subject_type->kind != IRON_TYPE_ENUM && !type_match &&
                !iron_type_is_integer(subject_type)) {
                char msg[512];
                const char *tname = iron_type_to_string(subject_type, ctx->arena);
                snprintf(msg, sizeof(msg),
                         "match is only supported on integer, enum and"
                         " interface subjects; got '%s'", tname ? tname : "unknown");
                emit_error(ctx, IRON_ERR_MATCH_SUBJECT_UNSUPPORTED,
                           ms->subject->span, msg,
                           "rewrite as an if/else chain");
            }
            Iron_Type *prev_subject = ctx->match_subject_type;
            ctx->match_subject_type = subject_type;
            for (int i = 0; i < ms->case_count; i++) {
                if (ms->cases[i]) check_stmt(ctx, ms->cases[i]);
            }
            ctx->match_subject_type = prev_subject;
            if (ms->else_body) check_stmt(ctx, ms->else_body);
            /* A type match (#179): each implementor at most once, and all of
             * them unless there is an else arm (the set of implementors is
             * closed: the whole program is known). */
            if (type_match) {
                const char *iname = subject_type->interface.decl->name;
                const char **seen = NULL;
                for (int i = 0; i < ms->case_count; i++) {
                    Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                    const char *tn = type_match_arm_name(mc);
                    if (!tn) continue;
                    bool dup = false;
                    for (int k = 0; k < (int)arrlen(seen); k++)
                        if (strcmp(seen[k], tn) == 0) dup = true;
                    if (dup) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "unreachable match arm: '%s' already covered", tn);
                        emit_error(ctx, IRON_ERR_UNREACHABLE_ARM, mc->pattern->span, msg,
                                   "an earlier arm already matches this; remove this arm or merge their bodies");
                    } else {
                        arrput(seen, tn);
                    }
                }
                if (!ms->else_body && subject_nullable) {
                    char msg[320];
                    snprintf(msg, sizeof(msg),
                             "non-exhaustive match: a '%s?' subject can be null", iname);
                    emit_error(ctx, IRON_ERR_NONEXHAUSTIVE_MATCH, ms->span, msg,
                               "add 'else -> ...' to handle null");
                } else if (!ms->else_body) {
                    char msg[512];
                    int pos = iron_sat_appendf(msg, 0, sizeof(msg),
                                               "non-exhaustive match: missing implementor(s) of '%s': ",
                                               iname);
                    bool missing = false;
                    for (int d = 0; d < ctx->program->decl_count; d++) {
                        Iron_Node *dn = ctx->program->decls[d];
                        if (!dn || dn->kind != IRON_NODE_OBJECT_DECL) continue;
                        Iron_ObjectDecl *od = (Iron_ObjectDecl *)dn;
                        if (!od->name || !object_implements(od, iname)) continue;
                        bool cov = false;
                        for (int k = 0; k < (int)arrlen(seen); k++)
                            if (strcmp(seen[k], od->name) == 0) cov = true;
                        if (cov) continue;
                        pos = iron_sat_appendf(msg, pos, sizeof(msg), "%s%s",
                                               missing ? ", " : "", od->name);
                        missing = true;
                    }
                    if (missing)
                        emit_error(ctx, IRON_ERR_NONEXHAUSTIVE_MATCH, ms->span, msg,
                                   "add 'else -> ...' or handle each implementor");
                }
                arrfree(seen);
            }
            /* An integer subject: the same constant twice is an
             * unreachable arm (and a duplicate C case label). */
            if (subject_type && iron_type_is_integer(subject_type)) {
                int64_t *seen_vals = NULL;
                for (int i = 0; i < ms->case_count; i++) {
                    Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                    if (!mc || !mc->pattern) continue;
                    /* A constant expression pattern (`-5`, `1 << 3`) becomes
                     * the literal it folds to: the lowering puts only
                     * integer literals in the switch table and took any
                     * other pattern for the default arm, so the arm never
                     * matched (#344). */
                    long long folded;
                    if (mc->pattern->kind != IRON_NODE_INT_LIT &&
                        try_get_constant_int(mc->pattern, &folded)) {
                        Iron_IntLit *lit = ARENA_ALLOC(ctx->arena, Iron_IntLit);
                        char buf[32];
                        snprintf(buf, sizeof(buf), "%lld", folded);
                        const char *text = iron_arena_strdup(ctx->arena, buf, strlen(buf));
                        if (lit && text) {
                            lit->kind = IRON_NODE_INT_LIT;
                            lit->span = mc->pattern->span;
                            lit->resolved_type = subject_type;
                            lit->value = text;
                            mc->pattern = (Iron_Node *)lit;
                        }
                    }
                    Iron_Node *pn = mc->pattern;
                    bool neg = false;
                    if (pn->kind == IRON_NODE_UNARY &&
                        ((Iron_UnaryExpr *)pn)->op == (Iron_OpKind)IRON_TOK_MINUS) {
                        neg = true;
                        pn = ((Iron_UnaryExpr *)pn)->operand;
                    }
                    if (!pn || pn->kind != IRON_NODE_INT_LIT ||
                        !((Iron_IntLit *)pn)->value) continue;
                    errno = 0;
                    int64_t v = strtoll(((Iron_IntLit *)pn)->value, NULL, 10);
                    if (errno == ERANGE) continue;
                    if (neg) v = -v;
                    bool dup = false;
                    for (int k = 0; k < (int)arrlen(seen_vals); k++)
                        if (seen_vals[k] == v) dup = true;
                    if (dup) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "unreachable match arm: value %lld already covered",
                                 (long long)v);
                        emit_error(ctx, IRON_ERR_UNREACHABLE_ARM, mc->pattern->span, msg,
                                   "an earlier arm already matches this; remove this arm or merge their bodies");
                    } else {
                        arrput(seen_vals, v);
                    }
                }
                arrfree(seen_vals);
            }
            /* Exhaustiveness check */
            if (subject_type && subject_type->kind == IRON_TYPE_ENUM) {
                Iron_EnumDecl *ed = subject_type->enu.decl;
                if (ed && ed->has_payloads) {
                    bool *covered = iron_arena_alloc(ctx->arena,
                        sizeof(bool) * (size_t)ed->variant_count, _Alignof(bool));
                    if (!covered) { /* HARD-09 REPLACE (typecheck.c:check_stmt MATCH covered payload) */ return; }
                    memset(covered, 0, sizeof(bool) * (size_t)ed->variant_count);
                    bool has_catch_all = (ms->else_body != NULL);
                    for (int i = 0; i < ms->case_count; i++) {
                        Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                        if (!mc || !mc->pattern) continue;
                        /* A bare unit variant (`Empty ->`) is parsed as an
                         * identifier expression; it covers its variant just
                         * as `Tok.Empty ->` does. */
                        const char *vname = NULL;
                        bool bare_ident = false;
                        if (mc->pattern->kind == IRON_NODE_PATTERN) {
                            Iron_Pattern *pp = (Iron_Pattern *)mc->pattern;
                            vname = pp->variant_name;
                        } else if (mc->pattern->kind == IRON_NODE_IDENT) {
                            Iron_Ident *pid = (Iron_Ident *)mc->pattern;
                            if (pid->resolved_sym &&
                                pid->resolved_sym->sym_kind == IRON_SYM_ENUM_VARIANT &&
                                pid->resolved_sym->type &&
                                iron_type_equals(pid->resolved_sym->type, subject_type)) {
                                vname = pid->name;
                                bare_ident = true;
                            }
                        }
                        if (!vname) continue;
                        int vi = find_variant_index(ed, vname);
                        if (vi < 0) {
                            /* Unknown variant — already reported by resolver; skip */
                            continue;
                        }
                        if (covered[vi]) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "unreachable match arm: variant '%s' already covered",
                                     vname);
                            emit_error(ctx, IRON_ERR_UNREACHABLE_ARM, mc->pattern->span,
                                       msg, "an earlier arm already matches this; remove this arm or merge their bodies");
                        } else {
                            covered[vi] = true;
                        }
                        /* Arity of a bare identifier arm (`X ->` naming a
                         * payload variant binds nothing). A pattern arm's
                         * arity is checked where its bindings are defined
                         * (tc_define_pattern_bindings), at every depth. */
                        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];
                        if (bare_ident && ev->payload_count != 0) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "%s expects %d field(s) but pattern has 0",
                                     vname, ev->payload_count);
                            emit_error(ctx, IRON_ERR_PATTERN_ARITY, mc->pattern->span,
                                       msg, NULL);
                        }
                    }
                    if (!has_catch_all) {
                        /* Check for missing variants */
                        int missing_count = 0;
                        for (int i = 0; i < ed->variant_count; i++) {
                            if (!covered[i]) missing_count++;
                        }
                        if (missing_count > 0) {
                            char msg[512];
                            int pos = iron_sat_appendf(msg, 0, sizeof(msg),
                                               "non-exhaustive match: missing variant(s): ");
                            bool first = true;
                            for (int i = 0; i < ed->variant_count; i++) {
                                if (!covered[i]) {
                                    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                                    if (!first) pos = iron_sat_appendf(msg, pos, sizeof(msg), ", ");
                                    pos = iron_sat_appendf(msg, pos, sizeof(msg), "%s", ev->name);
                                    first = false;
                                }
                            }
                            emit_error(ctx, IRON_ERR_NONEXHAUSTIVE_MATCH, ms->span,
                                       msg, "add 'else -> ...' or handle each variant");
                        }
                    } else if (!(ctx->program && ctx->program->user_source_start_line > 0 &&
                                 ms->span.line < (uint32_t)ctx->program->user_source_start_line)) {
                        /* else arm present: emit info note listing which variants it catches
                         * (not for the prepended standard library, whose notes the user
                         * cannot act on). */
                        int uncovered_count = 0;
                        for (int i = 0; i < ed->variant_count; i++) {
                            if (!covered[i]) uncovered_count++;
                        }
                        if (uncovered_count > 0) {
                            char msg[512];
                            int pos = iron_sat_appendf(msg, 0, sizeof(msg), "else catches: ");
                            bool first = true;
                            for (int i = 0; i < ed->variant_count; i++) {
                                if (!covered[i]) {
                                    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                                    if (!first) pos = iron_sat_appendf(msg, pos, sizeof(msg), ", ");
                                    pos = iron_sat_appendf(msg, pos, sizeof(msg), "%s", ev->name);
                                    first = false;
                                }
                            }
                            (void)pos;  /* suppress unused-variable warning */
                            const char *note_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                            if (!note_copy) { /* HARD-09 REPLACE (typecheck.c:check_stmt MATCH else-note) */ return; }
                            iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE, 0,
                                           ms->span, note_copy, NULL);
                        }
                    }
                } else if (ed) {
                    /* Plain enum (no payloads): check ident/pattern-based variant coverage */
                    int vc = ed->variant_count;
                    /* FIX-04 / audit row 13 — replace the former fixed-size
                     * `bool covered[256]` + `if (vc > 256) vc = 256;` silent
                     * truncation with a dynamically-sized buffer so plain
                     * enums with more than 256 variants are checked
                     * correctly instead of having silently-unchecked tail
                     * variants report spurious non-exhaustive match errors.
                     * HARD-09 REPLACE (Plan 01-04) — calloc OOM now causes
                     * us to skip the exhaustiveness check gracefully rather
                     * than abort. Pre-HARD-09 this was iron_oom_abort.
                     * vc is bounded by int so the cast to size_t is safe;
                     * the max(1, vc) guard keeps calloc(0) well-defined. */
                    size_t covered_n = (size_t)(vc > 0 ? vc : 1);
                    bool *covered = (bool *)calloc(covered_n, sizeof(bool));
                    if (!covered) {
                        /* HARD-09 REPLACE (match-exhaustiveness covered[]) —
                         * skip the exhaustiveness check on OOM rather than
                         * abort. Downstream users see an incomplete-match
                         * diagnostic only for the arms they actually wrote;
                         * the OOM itself is not user-visible. */
                        return;
                    }

                    for (int ci = 0; ci < ms->case_count; ci++) {
                        if (!ms->cases[ci]) continue;
                        Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[ci];
                        if (!mc->pattern) continue;

                        const char *vname = NULL;
                        if (mc->pattern->kind == IRON_NODE_IDENT) {
                            Iron_Ident *pid = (Iron_Ident *)mc->pattern;
                            if (pid->resolved_sym &&
                                pid->resolved_sym->sym_kind == IRON_SYM_ENUM_VARIANT &&
                                pid->resolved_sym->type &&
                                iron_type_equals(pid->resolved_sym->type, subject_type)) {
                                vname = pid->name;
                            }
                        } else if (mc->pattern->kind == IRON_NODE_ENUM_CONSTRUCT) {
                            Iron_EnumConstruct *pec = (Iron_EnumConstruct *)mc->pattern;
                            if (strcmp(pec->enum_name, ed->name) == 0) {
                                vname = pec->variant_name;
                            }
                        } else if (mc->pattern->kind == IRON_NODE_PATTERN) {
                            Iron_Pattern *pp = (Iron_Pattern *)mc->pattern;
                            if (!pp->enum_name || strcmp(pp->enum_name, ed->name) == 0) {
                                vname = pp->variant_name;
                            }
                        }
                        if (vname) {
                            for (int vi = 0; vi < vc; vi++) {
                                Iron_EnumVariant *ev =
                                    (Iron_EnumVariant *)ed->variants[vi];
                                if (ev && strcmp(ev->name, vname) == 0) {
                                    if (covered[vi]) {
                                        char msg[256];
                                        snprintf(msg, sizeof(msg),
                                                 "duplicate match arm for variant '%s'",
                                                 vname);
                                        emit_error(ctx, IRON_ERR_DUPLICATE_MATCH_ARM,
                                                   mc->pattern->span, msg, NULL);
                                    }
                                    covered[vi] = true;
                                    break;
                                }
                            }
                        }
                    }

                    if (!ms->else_body) {
                        char uncovered_names[1024];
                        uncovered_names[0] = '\0';
                        int uncovered_count = 0;
                        for (int vi = 0; vi < vc; vi++) {
                            if (!covered[vi]) {
                                Iron_EnumVariant *ev =
                                    (Iron_EnumVariant *)ed->variants[vi];
                                if (ev) {
                                    if (uncovered_count > 0)
                                        strncat(uncovered_names, ", ",
                                                sizeof(uncovered_names) - strlen(uncovered_names) - 1);
                                    strncat(uncovered_names, ev->name,
                                            sizeof(uncovered_names) - strlen(uncovered_names) - 1);
                                    uncovered_count++;
                                }
                            }
                        }
                        if (uncovered_count > 0) {
                            char msg[1280];
                            snprintf(msg, sizeof(msg),
                                     "non-exhaustive match: uncovered variant(s): %s",
                                     uncovered_names);
                            emit_error(ctx, IRON_ERR_NONEXHAUSTIVE_MATCH,
                                       ms->subject->span, msg,
                                       "add the missing variants or an else clause");
                        }
                    }
                    /* FIX-04 row 13 — release the dynamic covered[] buffer. */
                    free(covered);
                }
            } else if (!ms->else_body && !type_match &&
                       !(subject_type && subject_type->kind == IRON_TYPE_ERROR)) {
                /* Non-enum subject without else clause (a type match checks
                 * its implementors above) */
                emit_error(ctx, IRON_ERR_NONEXHAUSTIVE_MATCH,
                           ms->subject->span,
                           "match on non-enum type requires else clause",
                           "add an else clause");
            }
            break;
        }

        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)node;
            tc_push_scope(ctx, IRON_SCOPE_BLOCK);
            Iron_Type *tsubj = ctx->match_subject_type;
            if (tsubj && tsubj->kind == IRON_TYPE_INTERFACE && tsubj->interface.decl) {
                /* A type match arm (#179): `Circle(c)` or `Circle` names an
                 * implementor; c is a read-only view of the payload. */
                const char *tn = type_match_arm_name(mc);
                Iron_Symbol *ts = tn ? iron_scope_lookup(ctx->global_scope, tn) : NULL;
                Iron_Type *tt = ts && ts->sym_kind == IRON_SYM_TYPE ? ts->type : NULL;
                if (!tt || tt->kind != IRON_TYPE_OBJECT ||
                    !object_implements(tt->object.decl, tsubj->interface.decl->name)) {
                    char msg[320];
                    snprintf(msg, sizeof(msg),
                             "match arm '%s' is not an implementor of '%s'",
                             tn ? tn : "?", tsubj->interface.decl->name);
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH,
                               mc->pattern ? mc->pattern->span : mc->span, msg,
                               "name an object that implements the interface, e.g. `Circle(c) -> ...`");
                } else if (mc->pattern && mc->pattern->kind == IRON_NODE_PATTERN) {
                    Iron_Pattern *p = (Iron_Pattern *)mc->pattern;
                    if (p->binding_count > 1) {
                        emit_error(ctx, IRON_ERR_PATTERN_ARITY, p->span,
                                   "a type match arm binds the whole value: use one name, e.g. `Circle(c)`",
                                   NULL);
                    } else if (p->binding_count == 1 && p->nested_patterns &&
                               p->nested_patterns[0]) {
                        /* The slot holds the whole object, not an enum
                         * payload, so a nested pattern there has nothing to
                         * take apart (#1549). Rejected on the slot itself, so
                         * `In.X(_)` and a unit variant are caught too. Its
                         * names get the error type to keep the body quiet. */
                        Iron_Node *nested = p->nested_patterns[0];
                        const char *en = nested->kind == IRON_NODE_PATTERN &&
                            ((Iron_Pattern *)nested)->enum_name
                            ? ((Iron_Pattern *)nested)->enum_name : "?";
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "nested pattern is a variant of '%s' but a type match"
                                 " arm binds the whole '%s' value",
                                 en, tn ? tn : "?");
                        emit_error(ctx, IRON_ERR_TYPE_MISMATCH, nested->span, msg,
                                   "bind the value to one name, e.g. `Circle(c)`, and use"
                                   " its fields inside the arm");
                        tc_define_pattern_bindings(
                            ctx, iron_type_make_primitive(IRON_TYPE_ERROR), nested);
                    } else if (p->binding_count == 1 && p->binding_names &&
                               p->binding_names[0]) {
                        tc_define(ctx, p->binding_names[0], IRON_SYM_VARIABLE,
                                  mc->pattern, p->span, false, tt);
                    }
                }
                if (mc->body) check_stmt(ctx, mc->body);
                tc_pop_scope(ctx);
                break;
            }
            if (mc->pattern && mc->pattern->kind == IRON_NODE_PATTERN) {
                Iron_Pattern *top = (Iron_Pattern *)mc->pattern;
                Iron_Type *subj = ctx->match_subject_type;
                if (top->enum_name && subj && subj->kind == IRON_TYPE_ENUM &&
                    subj->enu.decl && subj->enu.decl->name &&
                    strcmp(top->enum_name, subj->enu.decl->name) != 0) {
                    const char *want = iron_type_to_string(subj, ctx->arena);
                    char msg[512];
                    snprintf(msg, sizeof(msg),
                             "match arm pattern is a variant of '%s' but the"
                             " subject has type '%s'",
                             top->enum_name, want ? want : "?");
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->pattern->span,
                               msg, "use a variant of the subject's enum");
                }
                /* A variant pattern is never an arm of an integer subject
                 * (#1550).  Its bindings take the error type, so a body
                 * that uses them reports nothing more. */
                Iron_Type *bind_subj = ctx->match_subject_type;
                if (subj && iron_type_is_integer(subj)) {
                    const char *want = iron_type_to_string(subj, ctx->arena);
                    char msg[512];
                    if (top->enum_name) {
                        snprintf(msg, sizeof(msg),
                                 "match arm pattern is a variant of '%s' but the"
                                 " subject has type '%s'",
                                 top->enum_name, want ? want : "?");
                    } else {
                        snprintf(msg, sizeof(msg),
                                 "match arm pattern '%s' is an enum variant but the"
                                 " subject has type '%s'",
                                 top->variant_name ? top->variant_name : "?",
                                 want ? want : "?");
                    }
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->pattern->span,
                               msg, "an integer subject takes integer constants as arms");
                    bind_subj = iron_type_make_primitive(IRON_TYPE_ERROR);
                } else if (!top->enum_name && top->variant_name && subj &&
                           subj->kind == IRON_TYPE_ENUM && subj->enu.decl &&
                           find_variant_index(subj->enu.decl, top->variant_name) < 0) {
                    /* An unqualified pattern names a variant of the
                     * subject's enum; another enum's variant, or no variant
                     * at all, used to reach the C compiler. */
                    Iron_EnumDecl *sed = subj->enu.decl;
                    char msg[512];
                    snprintf(msg, sizeof(msg), "enum '%s' has no variant '%s'",
                             sed->name ? sed->name : "?", top->variant_name);
                    emit_error(ctx, IRON_ERR_UNKNOWN_VARIANT, mc->pattern->span, msg,
                               iron_enum_variant_help(ctx->arena, sed, top->variant_name));
                    bind_subj = iron_type_make_primitive(IRON_TYPE_ERROR);
                }
                /* Recursively define all binding variables (including nested patterns) */
                tc_define_pattern_bindings(ctx, bind_subj, mc->pattern);
            } else if (mc->pattern) {
                Iron_Type *subj = ctx->match_subject_type;
                bool subj_enum = subj && subj->kind == IRON_TYPE_ENUM && subj->enu.decl;
                /* Bare variant pattern: enum variant names share one global
                 * namespace, so `X` may have resolved to another enum's
                 * variant of the same name.  Rebind it to the subject's. */
                if (subj_enum && mc->pattern->kind == IRON_NODE_IDENT) {
                    Iron_Ident *pid = (Iron_Ident *)mc->pattern;
                    Iron_Symbol *ps = pid->resolved_sym;
                    Iron_EnumDecl *sed = subj->enu.decl;
                    int vi = find_variant_index(sed, pid->name);
                    if (ps && ps->sym_kind == IRON_SYM_ENUM_VARIANT && vi >= 0 &&
                        !iron_type_equals(ps->type, subj)) {
                        Iron_Symbol *vs = iron_symbol_create(ctx->arena, pid->name,
                            IRON_SYM_ENUM_VARIANT, sed->variants[vi],
                            sed->variants[vi]->span);
                        if (vs) {
                            vs->type = subj;
                            vs->is_pub = sed->is_pub;
                            pid->resolved_sym = vs;
                        }
                    }
                    /* A local of a variant's name is not a variant arm. */
                    if (ps && ps->sym_kind == IRON_SYM_ENUM_VARIANT && vi >= 0)
                        report_private_enum(ctx, sed, pid->span);
                }
                /* Non-pattern (e.g. integer literal) — check as expression.
                 * A variant-ident pattern takes its (possibly rebound)
                 * symbol's type; a scope lookup by name would find the
                 * first enum that declared that variant name. */
                Iron_Type *pt = NULL;
                if (mc->pattern->kind == IRON_NODE_IDENT &&
                    ((Iron_Ident *)mc->pattern)->resolved_sym &&
                    ((Iron_Ident *)mc->pattern)->resolved_sym->sym_kind == IRON_SYM_ENUM_VARIANT &&
                    ((Iron_Ident *)mc->pattern)->resolved_sym->type) {
                    Iron_Ident *pid = (Iron_Ident *)mc->pattern;
                    pt = pid->resolved_sym->type;
                    pid->resolved_type = pt;
                } else {
                    pt = check_expr(ctx, mc->pattern);
                }
                if (subj_enum && pt && pt->kind == IRON_TYPE_ENUM &&
                    !iron_type_equals(pt, subj)) {
                    const char *want = iron_type_to_string(subj, ctx->arena);
                    const char *got  = iron_type_to_string(pt, ctx->arena);
                    char msg[512];
                    snprintf(msg, sizeof(msg),
                             "match arm pattern is a variant of '%s' but the"
                             " subject has type '%s'",
                             got ? got : "?", want ? want : "?");
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->pattern->span,
                               msg, "use a variant of the subject's enum");
                } else if (pt && pt->kind != IRON_TYPE_ERROR &&
                           !iron_type_is_integer(pt) &&
                           ((subj && iron_type_is_integer(subj)) ||
                            (subj_enum && pt->kind != IRON_TYPE_ENUM))) {
                    /* An arm of a type the subject can never have is dead
                     * (#1550).  Integer arms are left alone here: a literal
                     * is Int while the subject may be UInt8. */
                    const char *want = iron_type_to_string(subj, ctx->arena);
                    const char *got  = iron_type_to_string(pt, ctx->arena);
                    char msg[512];
                    if (pt->kind == IRON_TYPE_ENUM) {
                        snprintf(msg, sizeof(msg),
                                 "match arm pattern is a variant of '%s' but the"
                                 " subject has type '%s'",
                                 pt->enu.decl && pt->enu.decl->name
                                     ? pt->enu.decl->name : (got ? got : "?"),
                                 want ? want : "?");
                    } else {
                        snprintf(msg, sizeof(msg),
                                 "match arm pattern has type '%s' but the"
                                 " subject has type '%s'",
                                 got ? got : "?", want ? want : "?");
                    }
                    emit_error(ctx, IRON_ERR_TYPE_MISMATCH, mc->pattern->span,
                               msg, subj_enum
                                   ? "use a variant of the subject's enum"
                                   : "an integer subject takes integer constants as arms");
                }
            }
            if (mc->body) check_stmt(ctx, mc->body);
            tc_pop_scope(ctx);
            break;
        }

        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            /* Phase 32 DEFER-01: `defer` accepts any statement. The body is
             * type-checked as a STATEMENT (check_stmt) in the enclosing scope.
             * check_stmt's IRON_NODE_BLOCK arm pushes its own child scope, so
             * locals declared inside `defer { ... }` type-check; the
             * IRON_NODE_FREE arm preserves the `defer free` validation; plain
             * expression-statements fall through to check_stmt's expression
             * handling. The Phase-21 E0276 gate is GONE — this is the
             * LSP-parity-relevant change (`ironc check` stops after analyze,
             * so removal here is what makes general defer pass `check`). */
            {
                int saved_depth = ctx->loop_depth;
                ctx->loop_depth = 0;   /* a deferred body runs at scope exit */
                ctx->defer_depth++;
                if (ds->expr) check_stmt(ctx, ds->expr);
                ctx->defer_depth--;
                ctx->loop_depth = saved_depth;
            }
            break;
        }

        case IRON_NODE_FREE: {
            Iron_FreeStmt *frs = (Iron_FreeStmt *)node;
            check_expr(ctx, frs->expr);
            /* Phase 21 POL-04: free target must be a bare identifier. */
            if (frs->expr && frs->expr->kind != IRON_NODE_IDENT) {
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_FREE_NOT_BINDING, frs->span,
                               "`free` target must be a binding name,"
                               " not an expression",
                               NULL);
            }
            break;
        }

        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            check_expr(ctx, ls->expr);
            /* Phase 21 POL-05: leak target must be a bare identifier. */
            if (ls->expr && ls->expr->kind != IRON_NODE_IDENT) {
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_LEAK_NOT_BINDING, ls->span,
                               "`leak` target must be a binding name,"
                               " not an expression",
                               NULL);
            }
            break;
        }

        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            check_pool(ctx, ss->pool_expr);
            {
                /* A `return` in the body ends the task, not the enclosing
                 * function: it is not checked against that function's
                 * return type (a spawn in `func f() -> Int` returning a
                 * String was rejected with E0215). */
                int saved_depth = ctx->loop_depth;
                int saved_defer = ctx->defer_depth;
                Iron_Type *saved_ret = ctx->current_return_type;
                ReturnTarget saved_return_target = ctx->return_target;
                ctx->loop_depth = 0;
                ctx->defer_depth = 0;
                ctx->current_return_type = NULL;
                ctx->return_target = RETURN_TO_SPAWN;
                unsigned saved_target = ctx->target_features;
                ctx->target_features = 0;
                if (ss->body) check_stmt(ctx, ss->body);
                ctx->target_features = saved_target;
                ctx->return_target = saved_return_target;
                ctx->loop_depth = saved_depth;
                ctx->defer_depth = saved_defer;
                ctx->current_return_type = saved_ret;
            }

            /* The task's result type is the type of the body's first
             * `return value`, at any depth (a body may return from both
             * arms of an if); every other return must agree with it. */
            {
                Iron_ReturnStmt **rets = NULL;
                spawn_returns(ss->body, &rets);
                Iron_Type *body_ret = NULL;
                for (int i = 0; i < (int)arrlen(rets); i++) {
                    Iron_Type *t = ((Iron_ExprNode *)rets[i]->value)->resolved_type;
                    if (!t || t->kind == IRON_TYPE_ERROR) continue;
                    if (!body_ret) {
                        body_ret = t;
                    } else if (!types_assignable(body_ret, t) &&
                               !is_int_literal_narrowing(body_ret, t, rets[i]->value)) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "return type mismatch: the spawn body returns '%s', got '%s'",
                                 iron_type_to_string(body_ret, ctx->arena),
                                 iron_type_to_string(t, ctx->arena));
                        emit_error(ctx, IRON_ERR_RETURN_TYPE, rets[i]->span, msg,
                                   "every return of a spawn body gives the value await yields: return one type");
                    }
                }
                arrfree(rets);
                /* no `return value`: the task returns nothing (lowered as a
                 * void function); await still types it Int, as before */
                ss->result_type = body_ret;
            }
            break;
        }

        /* HARD-04: graceful no-op on parser ErrorNode — no further analysis. */
        case IRON_NODE_ERROR:
            break;

        /* HARD-04: sentinel — never a real node kind. */
        case IRON_NODE_COUNT:
            break;

        /* -Wswitch-enum opt-out: check_stmt handles every statement kind
         * explicitly; any remaining Iron_NodeKind (expression kinds, helpers
         * like PARAM / FIELD / TYPE_ANNOTATION) is treated as an expression-
         * used-as-statement and routed through check_expr. */
        default:
            /* Expression used as statement */
            ctx->stmt_expr = node;
            check_expr(ctx, node);
            break;
    }
}

static void check_block_stmts(TypeCtx *ctx, Iron_Node **stmts, int count) {
    /* Narrowing an early exit leaves behind lasts until the end of the
     * block: restore the map on the way out so it never reaches the code
     * after the block (or another function with a same-named binding). */
    NarrowEntry *saved = narrowing_copy(ctx);
    int kill_mark = narrowing_mark(ctx);
    for (int i = 0; i < count; i++) {
        /* HARD-05: cancel poll at top of block-statement bulk walker. */
        if (iron_cancel_requested(ctx->cancel_flag)) break;
        check_stmt(ctx, stmts[i]);
    }
    shfree(ctx->narrowed);
    ctx->narrowed = saved;
    narrowing_reapply_kills(ctx, kill_mark);
}

/* ── Phase 24 DROP-06: compute_has_user_copy_transitive cache-populator ──── */

/* True if this Iron_Type (or any field type recursively) has a user-defined
 * copy block. Result is cached into Iron_Type.has_user_copy_transitive +
 * .has_user_copy_cached so codegen can read the cached field directly
 * without a cross-TU helper call (I8 fix). Also caches the resolved
 * Iron_Type* into each Iron_Field.field_type_cached for emit_helpers.c. */
/* Recursive worker. `stack` holds the ObjectDecls currently being walked
 * (the in-progress path) so a self-referential by-value object — direct
 * (`object A { val x: A }`) or mutual (A→B→A) — ends the walk instead of
 * recursing forever (stack overflow). check_by_value_cycles reports it
 * (E0223). */
#define IRON_HUC_MAX_DEPTH 64
static bool compute_has_user_copy_rec(Iron_Type *t, TypeCtx *ctx,
                                      Iron_ObjectDecl **stack, int depth) {
    if (!t) return false;
    /* Only these kinds can hold a user copy. The rest are answered without
     * touching the memo: primitive types are process-wide singletons, and
     * the language server analyzes documents on several threads. */
    if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_NULLABLE &&
        !(t->kind == IRON_TYPE_ARRAY && t->array.size >= 0)) {
        return false;
    }
    if (t->has_user_copy_cached) return t->has_user_copy_transitive;
    bool result = false;
    /* `T?` and `[T; N]` hold their T by value: walk through them, so a
     * `val next: Node?` field is caught as the cycle it is. */
    if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner) {
        result = compute_has_user_copy_rec(t->nullable.inner, ctx, stack, depth);
        t->has_user_copy_transitive = result;
        t->has_user_copy_cached = true;
        return result;
    }
    if (t->kind == IRON_TYPE_ARRAY && t->array.size >= 0 && t->array.elem) {
        result = compute_has_user_copy_rec(t->array.elem, ctx, stack, depth);
        t->has_user_copy_transitive = result;
        t->has_user_copy_cached = true;
        return result;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && ctx->program) {
        Iron_ObjectDecl *od = t->object.decl;
        /* A by-value object type that (transitively) contains itself by
         * value has infinite size (E0223, check_by_value_cycles): stop
         * rather than recursing forever. */
        for (int si = 0; si < depth; si++) {
            if (stack[si] == od) return false;
        }
        if (depth >= IRON_HUC_MAX_DEPTH) return false;
        stack[depth] = od;
        /* (a) scan program->decls for MethodDecl nodes whose type_name == od->name
         * and which have is_copy=true. Methods are NOT stored on Iron_ObjectDecl;
         * they are top-level IRON_NODE_METHOD_DECL nodes (Plan 86 layout). */
        int mn = 0;
        Iron_MethodDecl **ms = iron_method_index_type_methods(tc_methods(ctx), od->name, &mn);
        for (int i = 0; i < mn && !result; i++)
            if (ms[i]->is_copy) result = true;
        /* (b) any field transitively has user copy — also populate field_type_cached */
        for (int i = 0; i < od->field_count && !result; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (!f || !f->type_ann) continue;
            Iron_Type *ft = resolve_type_annotation(ctx, f->type_ann);
            /* Cache the field's resolved type for emit_helpers.c codegen use */
            if (!f->field_type_cached) f->field_type_cached = ft;
            if (compute_has_user_copy_rec(ft, ctx, stack, depth + 1))
                result = true;
        }
    }
    t->has_user_copy_transitive = result;
    t->has_user_copy_cached = true;
    return result;
}

static bool compute_has_user_copy_transitive(Iron_Type *t, TypeCtx *ctx) {
    Iron_ObjectDecl *stack[IRON_HUC_MAX_DEPTH];
    return compute_has_user_copy_rec(t, ctx, stack, 0);
}

/* ── E0223: types that contain themselves by value ──────────────────────────
 * A value holds its object fields, the T of a `T?`, the elements of a tuple
 * and of a fixed array or bounded vector, the payloads of its enum variant
 * and the implementor held by an interface value, all inline. A type that
 * reaches itself along these edges has infinite size: `object N { val
 * next: N? }`, an implementor holding its own interface (`object B impl I {
 * val inner: I }`, #1251), an object holding an enum whose payload holds
 * the object, an enum whose payload is `E?` or `(Int, E)`. A list, a map or
 * set, `shared`, `weak`, a pointer, `Box` and a closure hold what they
 * refer to elsewhere and end the walk, as does an enum payload that is the
 * enum itself (a recursive enum keeps it in a heap cell).
 *
 * The check is a depth-first walk over the type declarations: a node met
 * again while it is still on the walk closes a cycle, reported once at the
 * node, with the path. */
typedef struct {
    char *key;
    int   value;   /* 1: on the walk, 2: done */
} CycNodeEntry;

typedef struct {
    TypeCtx       *ctx;
    CycNodeEntry  *nodes;      /* stb_ds string map */
    const char   **path;       /* display names on the walk (stb_ds) */
    char         **path_keys;  /* keys on the walk (stb_ds) */
} CycWalk;

static void cyc_visit_node(CycWalk *w, const char *key, const char *name,
                           Iron_Span span, Iron_Node *decl, Iron_Type *enum_t);

static void cyc_walk_type(CycWalk *w, Iron_Type *t, int depth) {
    if (!t || depth > 64) return;
    if (t->kind == IRON_TYPE_NULLABLE) {
        cyc_walk_type(w, t->nullable.inner, depth + 1);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            cyc_walk_type(w, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL,
                          depth + 1);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        if (t->array.size >= 0) cyc_walk_type(w, t->array.elem, depth + 1);
    } else if (t->kind == IRON_TYPE_OBJECT) {
        Iron_ObjectDecl *od = t->object.decl;
        /* Box, Map and Set (the objects that carry element types) hold
         * their elements elsewhere. */
        if (!od || !od->name || t->object.elem) return;
        char key[64];
        snprintf(key, sizeof(key), "o:%p", (void *)od);
        cyc_visit_node(w, key, od->name, od->span, (Iron_Node *)od, NULL);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_InterfaceDecl *id = t->interface.decl;
        if (!id || !id->name) return;
        char key[64];
        snprintf(key, sizeof(key), "i:%p", (void *)id);
        cyc_visit_node(w, key, id->name, id->span, (Iron_Node *)id, NULL);
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        /* (An instance over a type parameter is a template's: its uses
         * are checked through the real instances.) */
        if (!ed || !ed->name || !t->enu.variant_payload_types ||
            type_mentions_generic(t))
            return;
        char key[512];
        if (t->enu.mangled_name)
            snprintf(key, sizeof(key), "e:%s", t->enu.mangled_name);
        else
            snprintf(key, sizeof(key), "e:%p", (void *)ed);
        cyc_visit_node(w, key, iron_type_to_string(t, w->ctx->arena), ed->span,
                       (Iron_Node *)ed, t);
    }
    /* Anything else (scalars, String, lists, shared, weak, pointers,
     * closures) holds nothing inline that can lead back. */
}

/* The edges out of a type declaration. */
static void cyc_walk_decl(CycWalk *w, Iron_Node *decl, Iron_Type *enum_t) {
    TypeCtx *ctx = w->ctx;
    if (decl->kind == IRON_NODE_OBJECT_DECL) {
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
        if (od->is_patch || od->generic_param_count > 0 ||
            iron_generics_is_template(tc_objects(ctx), decl))
            return;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (!f || !f->type_ann) continue;
            /* (field_type_cached may hold a type from an earlier round,
             * before a generic instance existed.) */
            Iron_Type *ft = f->resolved_type ? f->resolved_type
                          : resolve_type_annotation(ctx, f->type_ann);
            cyc_walk_type(w, ft, 0);
        }
    } else if (decl->kind == IRON_NODE_INTERFACE_DECL) {
        /* An interface value holds any of its implementors. */
        Iron_InterfaceDecl *id = (Iron_InterfaceDecl *)decl;
        int n = 0;
        Iron_ObjectDecl **impls = iron_method_index_implementors(tc_methods(ctx), id->name, &n);
        for (int i = 0; i < n; i++) {
            Iron_ObjectDecl *od = impls[i];
            if (od->is_patch)
                od = od->target_type_name
                     ? iron_object_index_find(tc_objects(ctx), od->target_type_name) : NULL;
            if (!od || !od->name) continue;
            char key[64];
            snprintf(key, sizeof(key), "o:%p", (void *)od);
            cyc_visit_node(w, key, od->name, od->span, (Iron_Node *)od, NULL);
        }
    } else if (decl->kind == IRON_NODE_ENUM_DECL && enum_t) {
        Iron_EnumDecl *ed = (Iron_EnumDecl *)decl;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            Iron_Type **row = enum_t->enu.variant_payload_types[j];
            if (!ev || !row) continue;
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_Type *pt = row[k];
                /* The enum itself: a recursive payload, kept in a heap cell. */
                if (!pt) continue;
                if (enum_t->enu.payload_is_boxed && enum_t->enu.payload_is_boxed[j] &&
                    enum_t->enu.payload_is_boxed[j][k])
                    continue;
                if (pt == enum_t || iron_type_equals(pt, enum_t)) continue;
                cyc_walk_type(w, pt, 0);
            }
        }
    }
}

static void cyc_visit_node(CycWalk *w, const char *key, const char *name,
                           Iron_Span span, Iron_Node *decl, Iron_Type *enum_t) {
    ptrdiff_t at = shgeti(w->nodes, key);
    if (at >= 0 && w->nodes[at].value == 2) return;
    if (at >= 0) {
        /* On the walk: the path from that node back to it is a cycle. */
        int start = (int)arrlen(w->path_keys) - 1;
        while (start > 0 && strcmp(w->path_keys[start], key) != 0) start--;
        Iron_StrBuf sb = iron_strbuf_create(128);
        for (int i = start; i < (int)arrlen(w->path); i++)
            iron_strbuf_appendf(&sb, "%s -> ", w->path[i]);
        iron_strbuf_appendf(&sb, "%s", name);
        char msg[1024];
        snprintf(msg, sizeof(msg),
                 "circular by-value type: '%s' contains itself by value (%s)",
                 name, iron_strbuf_get(&sb));
        iron_strbuf_free(&sb);
        emit_error(w->ctx, IRON_ERR_CIRCULAR_TYPE, span, msg,
                   "break the cycle with indirection: a `shared T?` or `weak T` "
                   "field");
        /* Reported: no second report of another cycle through it. */
        w->nodes[at].value = 2;
        return;
    }
    shput(w->nodes, key, 1);
    arrput(w->path, name);
    char *kcopy = w->nodes[shgeti(w->nodes, key)].key;
    arrput(w->path_keys, kcopy);
    cyc_walk_decl(w, decl, enum_t);
    arrpop(w->path);
    arrpop(w->path_keys);
    shput(w->nodes, key, 2);
}

/* Before the bodies are checked: every object, interface and enum, and
 * the generic enum instances the declarations name (an error here comes
 * before the errors the infinite type leads to). */
static void check_by_value_cycles(CycWalk *w, Iron_Program *program) {
    TypeCtx *ctx = w->ctx;
    /* Objects first: a cycle is named from the first object on it. */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (od->is_patch || !od->name) continue;
        Iron_Type t = { .kind = IRON_TYPE_OBJECT };
        t.object.decl = od;
        cyc_walk_type(w, &t, 0);
    }
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_ENUM_DECL) continue;
        Iron_EnumDecl *ed = (Iron_EnumDecl *)d;
        if (ed->generic_param_count > 0 || !ed->name) continue;
        Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, ed->name);
        if (sym && sym->type && sym->type->kind == IRON_TYPE_ENUM)
            cyc_walk_type(w, sym->type, 0);
    }
    for (ptrdiff_t i = 0; i < shlen(ctx->mono_registry); i++)
        cyc_walk_type(w, ctx->mono_registry[i].value, 0);
}

/* After the bodies: the generic enum instances only they name. */
static void check_by_value_cycles_late(CycWalk *w) {
    for (ptrdiff_t i = 0; i < shlen(w->ctx->mono_registry); i++)
        cyc_walk_type(w, w->ctx->mono_registry[i].value, 0);
    shfree(w->nodes);
    arrfree(w->path);
    arrfree(w->path_keys);
}

/* ── Phase 28 ARENA-09 (Plan 28-03): transitive non-trivial-destructor walk ─
 * True if this Iron_Type (or any field type recursively) has a user-defined
 * `drop` block — i.e. a non-trivial destructor that an arena would skip on
 * reset()/restore(). Mirrors compute_has_user_copy_transitive but keys on
 * is_drop and does NOT cache (no dedicated Iron_Type cache field; the warning
 * fires at most once per heap(in:) / arena-block alloc site so the cost is
 * negligible). The `seen` depth guard prevents runaway recursion on cyclic
 * type graphs (forward-reference safety). */
static bool arena_type_has_nontrivial_dtor(Iron_Type *t, TypeCtx *ctx,
                                            int depth) {
    if (!t || depth > 32) return false;
    /* The object decls on the current walk, by depth (see below). */
    static _Thread_local Iron_ObjectDecl *walk_path[40];
    walk_path[depth] = NULL;
    /* A value that owns storage outside the arena has a destructor too, even
     * without a `drop` block: a list's buffer, a string, a map or set's
     * table, an rc reference, a closure's environment. An arena object
     * holding one leaked it on reset, with no warning (#330). */
    if (t->kind == IRON_TYPE_NULLABLE) return arena_type_has_nontrivial_dtor(t->nullable.inner, ctx, depth + 1);
    if (t->kind == IRON_TYPE_ARRAY)
        return (t->array.size < 0 && !t->array.is_bounded) ||
               arena_type_has_nontrivial_dtor(t->array.elem, ctx, depth + 1);
    if (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_RC ||
        t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_FUNC)
        return true;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name && t->object.elem &&
        (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0))
        return true;
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !ctx->program)
        return false;
    Iron_ObjectDecl *od = t->object.decl;
    /* An object met again on the walk (a circular by-value type, E0223
     * elsewhere) adds nothing: without this, an object with two fields of
     * its own type took 2^32 steps (ironc check hung). */
    for (int i = 0; i < depth; i++)
        if (walk_path[i] == od) return false;
    walk_path[depth] = od;
    /* (a) direct user `drop` block: methods live as top-level
     * IRON_NODE_METHOD_DECL nodes with type_name == od->name (Plan 86 layout). */
    int mn = 0;
    Iron_MethodDecl **ms = iron_method_index_type_methods(tc_methods(ctx), od->name, &mn);
    for (int i = 0; i < mn; i++)
        if (ms[i]->is_drop) return true;
    /* (b) any field whose type transitively has a non-trivial destructor. */
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f || !f->type_ann) continue;
        Iron_Type *ft = f->field_type_cached
                        ? f->field_type_cached
                        : resolve_type_annotation(ctx, f->type_ann);
        if (arena_type_has_nontrivial_dtor(ft, ctx, depth + 1)) return true;
    }
    return false;
}

/* ── READ-06: is_readonly_compatible_type — closed whitelist helper ─────── */

/* Determines whether a return type is readonly-compatible per spec §12 step 8.
 * Implements RESEARCH Pattern 4 closed whitelist with:
 *   - Pitfall 6 optimistic-cache for self-referential struct types
 *   - Pitfall 5 -Werror=switch-enum protection via explicit default arm
 *   - Pitfall 3 NULL resolved_type treated as INCOMPATIBLE (fail-safe)
 *
 * Compatible types: primitives (Int/Float/Bool/String + width variants + Void),
 *   IRON_TYPE_ARRAY with size >= 0 (fixed-size), IRON_TYPE_NULLABLE recursing
 *   on inner, IRON_TYPE_TUPLE recursing on elements, IRON_TYPE_OBJECT iff every
 *   field's resolved_type is compatible (transitive struct walk with cache),
 *   IRON_TYPE_ENUM iff every variant payload is compatible (payloadless
 *   C-like enums trivially pass; auto-boxed recursive payloads reject).
 *
 * Incompatible: IRON_TYPE_RC, IRON_TYPE_PTR, IRON_TYPE_FUNC, IRON_TYPE_INTERFACE,
 *   IRON_TYPE_GENERIC_PARAM, IRON_TYPE_ERROR, IRON_TYPE_NULL, and default
 *   (unknown). Dynamic arrays ([T], size == -1) are ALLOWED — see the ARRAY arm.
 */
static bool is_readonly_compatible_type(const Iron_Type *t, TypeCtx *ctx) {
    if (!t) return true;  /* void / NULL — OK; void return is always compatible */

    /* Cache check (Pitfall 6 — break self-referential recursion for OBJECT types) */
    if (t->kind == IRON_TYPE_OBJECT && t->readonly_compat_cached) {
        return t->is_readonly_compatible;
    }

    switch (t->kind) {
        case IRON_TYPE_SIMD:
        /* ── Whitelisted primitives ─────────────────────────────────────── */
        case IRON_TYPE_INT:    case IRON_TYPE_INT8:   case IRON_TYPE_INT16:
        case IRON_TYPE_INT32:  case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:   case IRON_TYPE_UINT8:  case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
        case IRON_TYPE_FLOAT:  case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
        case IRON_TYPE_BOOL:   case IRON_TYPE_STRING:
        case IRON_TYPE_VOID:
            return true;

        /* ── Fixed-size arrays ([T; N]), bounded vectors ([T; <=N]), dynamic lists ([T]) ── */
        case IRON_TYPE_ARRAY:
            /* Dynamic [T] (size == -1): allowed as readonly return because 'readonly'
             * means the method does not mutate self, not that it allocates nothing.
             * Stdlib String.split returns [String] from a readonly method — correct.
             * Fixed [T; N] and bounded [T; <=N] (size >= 0) also pass.
             * Phase 23 Plan 23-02: is_bounded covered by size >= 0 path. */
            return is_readonly_compatible_type(t->array.elem, ctx);

        /* ── Views: a window onto the receiver's data, never a write ─────── */
        case IRON_TYPE_VIEW:
            return !t->view.is_mut;

        /* ── Nullable (T?) — recurse on inner ───────────────────────────── */
        case IRON_TYPE_NULLABLE:
            return is_readonly_compatible_type(t->nullable.inner, ctx);

        /* ── Tuples — all elements must be compatible ────────────────────── */
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) {
                if (!is_readonly_compatible_type(t->tuple.elem_types[i], ctx))
                    return false;
            }
            return true;

        /* ── Object (struct) — transitive field walk with optimistic cache ─ */
        case IRON_TYPE_OBJECT: {
            if (!t->object.decl) return false;
            Iron_ObjectDecl *od = t->object.decl;
            /* Pitfall 6 optimistic-cache: set BEFORE recursing into fields.
             * If a field back-references T (self-referential struct), the
             * recursive call sees cached=true, compatible=true — breaks the
             * cycle. If any field is later found incompatible, the cache is
             * corrected before return. Worst case: a self-referential struct
             * with an incompatible field at depth > 1 may be transiently
             * misclassified on the first walk; subsequent walks see corrected
             * cache. For Phase 22, this edge case is extremely rare and the
             * optimistic default (safe for pure primitives + nullable back-refs)
             * is the correct choice. */
            ((Iron_Type *)t)->readonly_compat_cached = true;
            ((Iron_Type *)t)->is_readonly_compatible  = true;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                if (!f) continue;
                /* Pitfall 3: NULL type_ann / resolved field type = fail-safe REJECT.
                 * Iron_Field has no resolved_type field — field types are obtained
                 * via resolve_type_annotation (RESEARCH Pitfall 3 / FIX-03 §1). */
                Iron_Type *ft = f->type_ann
                    ? resolve_type_annotation(ctx, f->type_ann)
                    : NULL;
                if (!ft || !is_readonly_compatible_type(ft, ctx)) {
                    ((Iron_Type *)t)->is_readonly_compatible = false;
                    return false;
                }
            }
            return true;
        }

        /* ── Pointer types — not readonly-compatible ─────────────────────── */
        case IRON_TYPE_PTR:
            return false;

        /* ── Enum (ADT) — compatible iff every variant payload is ─────────
         * Payloadless (C-like) enums — raylib's KeyboardKey, GamepadButton,
         * Gesture, CameraProjection, … — are plain value scalars and always
         * pass; rejecting them also transitively rejected every struct with
         * an enum field (Camera3D) and every Result[T, E] return. Payload-
         * carrying variants recurse into each payload type. Auto-boxed
         * (recursive) payloads are heap pointers under the hood — rejected,
         * mirroring the PTR arm's fail-safe stance. */
        case IRON_TYPE_ENUM: {
            if (t->readonly_compat_cached) return t->is_readonly_compatible;
            Iron_EnumDecl *ed = t->enu.decl;
            if (!ed) return false;
            if (!ed->has_payloads) return true;
            /* Optimistic-cache cycle break (mirrors the OBJECT arm): set the
             * result true BEFORE recursing so a payload that references this
             * enum terminates. Auto-boxed recursive payloads already reject via
             * the payload_is_boxed guard below; this additionally covers any
             * non-boxed indirect cycle (A payload B, B payload A). */
            ((Iron_Type *)t)->readonly_compat_cached = true;
            ((Iron_Type *)t)->is_readonly_compatible  = true;
            for (int vi = 0; vi < ed->variant_count; vi++) {
                Iron_EnumVariant *v = (Iron_EnumVariant *)ed->variants[vi];
                if (!v) continue;
                for (int pi = 0; pi < v->payload_count; pi++) {
                    if (v->payload_is_boxed && v->payload_is_boxed[pi]) {
                        ((Iron_Type *)t)->is_readonly_compatible = false;
                        return false;
                    }
                    Iron_Type *pt = NULL;
                    if (t->enu.variant_payload_types &&
                        t->enu.variant_payload_types[vi]) {
                        pt = t->enu.variant_payload_types[vi][pi];
                    }
                    if (!pt && v->payload_type_anns && v->payload_type_anns[pi]) {
                        pt = resolve_type_annotation(ctx, v->payload_type_anns[pi]);
                    }
                    /* Pitfall 3 fail-safe: unresolvable payload rejects. */
                    if (!pt || !is_readonly_compatible_type(pt, ctx)) {
                        ((Iron_Type *)t)->is_readonly_compatible = false;
                        return false;
                    }
                }
            }
            return true;
        }

        /* ── rc / weak rc handles — compatible iff the shared value is ───
         * A handle does not point into `self`: the value it reaches is
         * shared, and every holder may already change it (a readonly method
         * can push to an `rc [T]` field). Returning a handle therefore
         * exposes nothing the method could not change itself, and rejecting
         * it made every object with an rc field (a JSON tree, a graph
         * node) unreturnable from a readonly accessor. */
        case IRON_TYPE_RC:
            return is_readonly_compatible_type(t->rc.inner, ctx);
        case IRON_TYPE_WEAK_RC:
            return is_readonly_compatible_type(t->weak_rc.inner, ctx);

        /* ── All other types — not readonly-compatible ───────────────────── */
        case IRON_TYPE_FUNC:
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_GENERIC_PARAM:
        case IRON_TYPE_ERROR:
        case IRON_TYPE_NULL:
        default:
            /* Phase 23 BVEC: when IRON_TYPE_BVEC lands as a new kind, add
             * an explicit case here before the default arm. */
            return false;
    }
}

/* ── Check function / method declarations ────────────────────────────────── */

/* Duplicate recovery within a package uses the later signature for
 * diagnostics. A rejected client declaration must never change a symbol
 * shared with the prelude, including a built-in. */
static bool can_set_global_type(TypeCtx *ctx, Iron_Symbol *sym, Iron_Node *decl) {
    if (!sym) return false;
    if (sym->decl_node == decl) return true;
    Iron_Scope *prelude = ctx->program_scope ? ctx->program_scope->stdlib_scope : NULL;
    return !prelude || iron_scope_lookup_local(prelude, sym->name) != sym;
}

/* Foreign code may call a function it is given from any thread, at any
 * time until it lets go of it, and nothing in the program shows when
 * (#1452). So every function type an `extern func` takes must be
 * `threadsafe`: the value is then checked where it is made (E0840), in
 * every mode. This covers a function type written anywhere in the
 * parameter's type (a list, a tuple, a pointer, a type argument) and the
 * result of such a function type, which the foreign caller receives. The
 * parameters of a function type travel the other way and are not covered. */
static void check_foreign_func_types(TypeCtx *ctx, const Iron_FuncDecl *fd,
                                     const Iron_Param *p, Iron_Node *node, int depth) {
    if (!node || node->kind != IRON_NODE_TYPE_ANNOTATION || depth > 64) return;
    Iron_TypeAnnotation *ann = (Iron_TypeAnnotation *)node;
    if (ann->is_func) {
        if (!ann->is_threadsafe) {
            char msg[384];
            snprintf(msg, sizeof(msg),
                     "parameter '%s' of extern func '%s' takes a function that is not `threadsafe`",
                     p->name ? p->name : "?", fd->name ? fd->name : "?");
            emit_error(ctx, IRON_ERR_FOREIGN_FUNC_NOT_THREADSAFE, ann->span, msg,
                       "write `threadsafe func`: foreign code may call the function from any "
                       "thread, so what it captures must be safe to share");
        }
        check_foreign_func_types(ctx, fd, p, ann->func_return, depth + 1);
        return;
    }
    for (int i = 0; i < ann->generic_arg_count; i++)
        check_foreign_func_types(ctx, fd, p, ann->generic_args[i], depth + 1);
    for (int i = 0; i < ann->tuple_elem_count; i++)
        check_foreign_func_types(ctx, fd, p, ann->tuple_elems[i], depth + 1);
    check_foreign_func_types(ctx, fd, p, ann->array_elem_ann, depth + 1);
    check_foreign_func_types(ctx, fd, p, ann->pointer_pointee, depth + 1);
    check_foreign_func_types(ctx, fd, p, ann->rc_inner, depth + 1);
    check_foreign_func_types(ctx, fd, p, ann->weak_rc_inner, depth + 1);
}

/* The same rule for a function the parameter does not spell (#1981): one
 * that reaches foreign code in a field of an object the parameter hands
 * over, by value or behind a pointer or a handle, or in the payload of an
 * enum, at any depth. The walk follows resolved types, so a field of a
 * generic instance is read with its type arguments in place. It is
 * reported at the parameter and names the field or the variant, which is
 * where `threadsafe` has to be written.
 *
 * An interface value hands over whatever the object behind it holds, and
 * its methods, and its type does not say what that is (#2001). So an
 * interface type the parameter hands over, written in it or reached the
 * same way, must be a `threadsafe interface`, or be the type of a field
 * that carries the promise (`val l: threadsafe Listener`): every object
 * that implements the one, and every value stored in the other, is then
 * proved thread-safe (E0840), which a plain `func` field is not. The
 * promise counts on a field whose type is the interface itself, as it
 * does for the thread rule (thread_safety.c, part_of_object). */
typedef struct {
    TypeCtx *ctx;
    const Iron_FuncDecl *fd;
    const Iron_Param *p;
    struct { const void *key; int value; } *seen;   /* stb_ds: declarations and enum types entered */
    int found;
    bool too_deep;
} ForeignWalk;

static void foreign_walk_report(ForeignWalk *w, const char *where) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "parameter '%s' of extern func '%s' takes a function that is not `threadsafe`: %s",
             w->p->name ? w->p->name : "?", w->fd->name ? w->fd->name : "?", where);
    emit_error(w->ctx, IRON_ERR_FOREIGN_FUNC_NOT_THREADSAFE,
               w->p->type_ann ? w->p->type_ann->span : w->p->span, msg,
               "write `threadsafe func` there: foreign code may call the function from any "
               "thread, so what it captures must be safe to share");
    w->found++;
}

static void foreign_walk_report_interface(ForeignWalk *w, const Iron_Type *t, const char *where) {
    const char *name = t->interface.decl && t->interface.decl->name ? t->interface.decl->name : "?";
    char msg[512], help[512];
    if (where)
        snprintf(msg, sizeof(msg),
                 "parameter '%s' of extern func '%s' takes an interface value that is not "
                 "`threadsafe`: `%s`, in %s",
                 w->p->name ? w->p->name : "?", w->fd->name ? w->fd->name : "?", name, where);
    else
        snprintf(msg, sizeof(msg),
                 "parameter '%s' of extern func '%s' takes an interface value that is not "
                 "`threadsafe`: `%s`",
                 w->p->name ? w->p->name : "?", w->fd->name ? w->fd->name : "?", name);
    snprintf(help, sizeof(help),
             "declare `threadsafe interface %s`%s: foreign code may call the value's methods, "
             "and a function it holds, from any thread, so what is behind it must be safe to share",
             name, where && strncmp(where, "the field", 9) == 0
                       ? ", or write `threadsafe` before the field's type when the field holds the interface itself"
                       : "");
    emit_error(w->ctx, IRON_ERR_FOREIGN_FUNC_NOT_THREADSAFE,
               w->p->type_ann ? w->p->type_ann->span : w->p->span, msg,
               iron_arena_strdup(w->ctx->arena, help, strlen(help)));
    w->found++;
}

/* `where` is NULL until the walk has entered a declaration: a function
 * type met before that is written in the parameter and is reported there
 * by check_foreign_func_types. */
static void foreign_walk(ForeignWalk *w, const Iron_Type *t, const char *where, int depth) {
    if (!t || w->found >= 8) return;
    if (depth > 256) { w->too_deep = true; return; }
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC:
            if (!t->func.is_threadsafe && where) foreign_walk_report(w, where);
            foreign_walk(w, t->func.return_type, where, depth + 1);
            return;
        case IRON_TYPE_INTERFACE:
            if (!t->interface.decl || !t->interface.decl->is_threadsafe)
                foreign_walk_report_interface(w, t, where);
            return;
        case IRON_TYPE_NULLABLE: foreign_walk(w, t->nullable.inner, where, depth + 1); return;
        case IRON_TYPE_RC:       foreign_walk(w, t->rc.inner, where, depth + 1); return;
        case IRON_TYPE_WEAK_RC:  foreign_walk(w, t->weak_rc.inner, where, depth + 1); return;
        case IRON_TYPE_PTR:      foreign_walk(w, t->ptr.pointee, where, depth + 1); return;
        case IRON_TYPE_ARRAY:    foreign_walk(w, t->array.elem, where, depth + 1); return;
        case IRON_TYPE_VIEW:     foreign_walk(w, t->view.elem, where, depth + 1); return;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                foreign_walk(w, t->tuple.elem_types[i], where, depth + 1);
            return;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed || !t->enu.variant_payload_types) return;
            /* A generic enum has one declaration and a type per instance. */
            const void *key = t->enu.type_arg_count > 0 ? (const void *)t : (const void *)ed;
            if (hmgeti(w->seen, key) >= 0) return;
            hmput(w->seen, key, 1);
            const char *owner = iron_type_to_string(t, w->ctx->arena);
            for (int v = 0; v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                char at[256];
                snprintf(at, sizeof(at), "the payload of `%s.%s`", owner ? owner : "?",
                         ev->name ? ev->name : "?");
                for (int k = 0; k < ev->payload_count; k++)
                    foreign_walk(w, t->enu.variant_payload_types[v][k], at, depth + 1);
            }
            return;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            /* Box[T], Map[K, V], Set[T], Mutex[T], a channel: what they hold. */
            foreign_walk(w, t->object.elem, where, depth + 1);
            foreign_walk(w, t->object.elem2, where, depth + 1);
            if (!od || hmgeti(w->seen, (const void *)od) >= 0) return;
            hmput(w->seen, (const void *)od, 1);
            const char *owner = iron_type_to_string(t, w->ctx->arena);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (!f) continue;
                char at[256];
                /* The field's promise: every value stored there is proved. */
                if (f->is_threadsafe && f->resolved_type &&
                    f->resolved_type->kind == IRON_TYPE_INTERFACE) continue;
                snprintf(at, sizeof(at), "the field `%s.%s`", owner ? owner : "?",
                         f->name ? f->name : "?");
                foreign_walk(w, f->resolved_type, at, depth + 1);
            }
            return;
        }
        default:
            return;
    }
}

static void check_foreign_func_fields(TypeCtx *ctx, const Iron_FuncDecl *fd, const Iron_Param *p) {
    ForeignWalk w = { .ctx = ctx, .fd = fd, .p = p };
    foreign_walk(&w, p->resolved_type, NULL, 0);
    hmfree(w.seen);
    if (w.too_deep && !w.found)
        foreign_walk_report(&w, "its type is nested too deeply to tell");
}

static void check_func_decl(TypeCtx *ctx, Iron_FuncDecl *fd) {
    /* The entry point takes nothing or the command-line arguments,
     * `func main(args: [String])`. */
    if (fd->name && strcmp(fd->name, "main") == 0 && !fd->generic_param_count) {
        bool ok = fd->param_count <= 1;
        if (ok && fd->param_count == 1) {
            Iron_Param *p0 = (Iron_Param *)fd->params[0];
            Iron_Type *pt = p0 ? resolve_type_annotation(ctx, p0->type_ann) : NULL;
            ok = pt && pt->kind == IRON_TYPE_ARRAY && pt->array.size < 0 &&
                 !pt->array.is_bounded && pt->array.elem &&
                 pt->array.elem->kind == IRON_TYPE_STRING && !p0->is_var;
        }
        if (!ok)
            emit_error(ctx, IRON_ERR_TYPE_MISMATCH, fd->span,
                       "main takes no parameters or the command-line arguments",
                       "write `func main()` or `func main(args: [String])`");
    }
    /* Phase 33 OQ-02 unblock: register method-/func-level generic params
     * (`func Box.new[T]() -> Box[T]`, `func Box.unwrap[T]() -> *unchecked T`)
     * as in-scope IRON_TYPE_GENERIC_PARAM type symbols BEFORE resolving the
     * return-type and param-type annotations. Without this, the leading `[T]`
     * generic is never resolvable: resolve_type_annotation looks names up only
     * in ctx->global_scope (typecheck.c:1237), so `Box[T]` / `*unchecked T`
     * each emit E0202 "unknown type 'T'". Because box.iron is ALWAYS prepended
     * (check.c:431 / build.c), that single E0202 poisons EVERY compilation —
     * blocking the whole positive v4 corpus (deferred-items 33-01). We mirror
     * the enum-mono generic-binding pattern (typecheck.c:1309-1330): push a
     * temporary child scope holding the generic-param names, resolve
     * annotations against it, then restore. Narrow blast radius — only the
     * annotation-resolution window of one func decl is affected. */
    Iron_Scope *saved_global_scope = ctx->global_scope;
    if (fd->generic_param_count > 0 && fd->generic_params) {
        Iron_Scope *gen_scope = iron_scope_create(ctx->arena,
            ctx->global_scope, IRON_SCOPE_BLOCK);
        for (int gi = 0; gi < fd->generic_param_count; gi++) {
            /* PROT-03: assert kind on the generic-param node before the cast. */
            if (fd->generic_params[gi])
                IRON_NODE_ASSERT_KIND(fd->generic_params[gi], IRON_NODE_IDENT);
            Iron_Ident *gp = (Iron_Ident *)fd->generic_params[gi];
            if (!gp || !gp->name) continue;
            Iron_Symbol *gsym = iron_symbol_create(ctx->arena, gp->name,
                IRON_SYM_TYPE, NULL, (Iron_Span){0, 0, 0, 0, 0});
            gsym->type = generic_parameter_type(ctx->arena, gp);
            iron_scope_define(gen_scope, ctx->arena, gsym);
        }
        ctx->global_scope = gen_scope;
    }

    /* Resolve return type */
    Iron_Type *ret_type = NULL;
    if (fd->return_type) {
        ret_type = resolve_type_annotation(ctx, fd->return_type);
    } else {
        ret_type = iron_type_make_primitive(IRON_TYPE_VOID);
    }
    fd->resolved_return_type = ret_type;

    /* Phase 22 READ-06: declaration-site readonly return-type check.
     * Pitfall 2: use fd->is_readonly directly, NOT ctx->in_readonly_method
     * (which is unset for top-level functions at declaration-check time). */
    if (fd->is_readonly && ret_type &&
        ret_type->kind != IRON_TYPE_VOID &&
        !is_readonly_compatible_type(ret_type, ctx)) {
        const char *ts = iron_type_to_string(ret_type, ctx->arena);
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "readonly function return type '%s' is not readonly-compatible",
                 ts ? ts : "?");
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_READONLY_RETURN_TYPE, fd->span, msg,
                       "a readonly method returns only numbers, Bool, enums, fixed structs, [T; N], [T; <=N], tuples and T?: drop `readonly` to return other types");
    }

    /* Resolve param types */
    Iron_Type **param_types = NULL;
    if (fd->param_count > 0) {
        param_types = (Iron_Type **)iron_arena_alloc(
            ctx->arena, (size_t)fd->param_count * sizeof(Iron_Type *),
            _Alignof(Iron_Type *));
        if (!param_types) { /* HARD-09 REPLACE (typecheck.c:check_func_decl param_types) */ ctx->global_scope = saved_global_scope; return; }
    }
    for (int i = 0; i < fd->param_count; i++) {
        Iron_Param *p = (Iron_Param *)fd->params[i];
        param_types[i] = resolve_type_annotation(ctx, p->type_ann);
        p->resolved_type = param_types[i];
        if (fd->is_extern) {
            int before = ctx->diags ? ctx->diags->count : 0;
            check_foreign_func_types(ctx, fd, p, p->type_ann, 0);
            /* A function type written in the parameter is reported there;
             * the fields are looked at once that is settled. */
            if (!ctx->diags || ctx->diags->count == before) check_foreign_func_fields(ctx, fd, p);
        }
    }

    /* Phase 33 OQ-02: restore the real global scope now that all annotation
     * resolution (return + params) is done. Body checking + the function
     * symbol scope below must chain off the original global scope, not the
     * temporary generic-param scope. */
    ctx->global_scope = saved_global_scope;

    fd->resolved_param_types = param_types;
    if (fd->target_features || fd->multiversion) {
        if (fd->name && !strcmp(fd->name, "main"))
            emit_error(ctx, IRON_ERR_SIMD_TARGET, fd->span, "main must use the program baseline", NULL);
        for (int i = -1; fd->multiversion && i < fd->param_count; i++) {
            Iron_Type *t = i < 0 ? ret_type : param_types[i];
            if (t && t->kind == IRON_TYPE_SIMD && t->simd.lanes * iron_simd_lane_bits(t->simd.elem->kind) > 128)
                emit_error(ctx, IRON_ERR_SIMD_ABI, fd->span,
                           "wide SIMD arguments and results cannot cross a target boundary", "pass a view instead");
        }
    }

    /* Build and assign function type to the global symbol */
    Iron_Symbol *func_sym = iron_scope_lookup(ctx->global_scope, fd->name);
    Iron_Type *func_type = iron_type_make_func(ctx->arena, param_types,
                                                fd->param_count, ret_type);
    if (can_set_global_type(ctx, func_sym, (Iron_Node *)fd)) func_sym->type = func_type;

    /* Set return type context and check body */
    Iron_Type *prev_ret = ctx->current_return_type;
    ctx->current_return_type = (ret_type->kind != IRON_TYPE_VOID) ? ret_type : NULL;
    const char *prev_try_fn = ctx->try_fn_name;
    bool prev_try_lambda = ctx->try_in_lambda;
    ctx->try_fn_name = fd->name ? fd->name : "?";
    ctx->try_in_lambda = false;

    /* Push function scope, define params */
    tc_push_scope(ctx, IRON_SCOPE_FUNCTION);
    for (int i = 0; i < fd->param_count; i++) {
        Iron_Param *p = (Iron_Param *)fd->params[i];
        tc_define(ctx, p->name, IRON_SYM_PARAM, fd->params[i], p->span,
                  p->is_var, param_types[i]);
    }

    unsigned saved_target = ctx->target_features;
    /* A dispatched body may call baseline helpers, but its clones use differing vector ABIs. */
    ctx->target_features = fd->multiversion ? IRON_CPU_DISPATCH_CONTEXT : fd->target_features;
    if (fd->body && fd->body->kind == IRON_NODE_BLOCK) {
        Iron_Block *body = (Iron_Block *)fd->body;
        check_block_stmts(ctx, body->stmts, body->stmt_count);
    }
    ctx->target_features = saved_target;

    /* Phase 4 Plan 04-01 (EDIT-07): missing-return walker (code 236).
     * Runs AFTER body check so `current_return_type` narrowing and
     * return-expr type-checks have already published diagnostics. */
    check_missing_return(ctx, fd);

    tc_pop_scope(ctx);
    ctx->current_return_type = prev_ret;
    ctx->try_fn_name = prev_try_fn;
    ctx->try_in_lambda = prev_try_lambda;
}

static void check_method_decl_inner(TypeCtx *ctx, Iron_MethodDecl *md);

static void check_method_decl(TypeCtx *ctx, Iron_MethodDecl *md) {
    /* `func drop()` is the destructor's C name (<Type>_drop): the drop glue
     * called it at scope exit as well, so an explicit `j.drop()` ran it twice
     * (#324). The destructor is written `drop { ... }`. (`copy()` is free:
     * the copy glue is <Type>_copied.) */
    if (md && md->method_name && !md->is_drop && !md->is_copy && !md->is_synth_accessor &&
        strcmp(md->method_name, "drop") == 0) {
        emit_error(ctx, IRON_ERR_ACCESSOR_NAME_RESERVED, md->span,
                   "a method cannot be named 'drop': it is the destructor",
                   "write `drop { ... }` for the destructor, or give the method another name");
    }
    if (md && md->method_name && strcmp(md->method_name, GENERATED_FIELDS_NAME) == 0) {
        emit_error(ctx, IRON_ERR_GENERATED_ONLY, md->span,
                   "'__fields' is reserved for code the compiler generates",
                   "give the member another name");
    }
    bool saved = ctx->in_iface_default;
    const char *saved_file = ctx->body_file;
    ctx->in_iface_default = md && md->is_iface_default;
    ctx->body_file = md ? md->span.filename : NULL;
    if (md) ctx->body_span = md->span;
    check_method_decl_inner(ctx, md);
    ctx->in_iface_default = saved;
    ctx->body_file = saved_file;
}

static void check_method_decl_inner(TypeCtx *ctx, Iron_MethodDecl *md) {
    /* Array extension method stubs: generic type params (T, U) are not real
     * types in scope.  Return type resolution for call sites is handled by
     * resolve_array_ext_method().  Skip full type checking of stubs. */
    if (md->is_array_extension) {
        /* The stdlib's stubs have empty bodies and dispatch to intrinsics;
         * a method with a body would need one instance per element type,
         * which nothing generates yet. */
        if (md->body && md->body->kind == IRON_NODE_BLOCK &&
            ((Iron_Block *)md->body)->stmt_count > 0) {
            emit_error(ctx, IRON_ERR_ARRAY_EXT_BODY, md->span,
                       "list extension methods cannot have a body",
                       "write a function that takes the list as a parameter");
        }
        return;
    }

    /* Resolve return type.
     *
     * Phase 85 INIT-11: init always returns Self implicitly. The parser
     * rejects explicit return types on init (md->return_type stays NULL).
     * Resolve it here to the enclosing object type so HIR/LIR lowering emits
     * a function returning the object, and the named-init call site
     * (Type.name(args)) recovers the constructed value as the call's result.
     * The anonymous-init path still flows through the v2.2 positional
     * construction fallback (designated-initializer emit), bypassing the
     * init body entirely — the resolved type here is only consumed by the
     * method's own codegen and by named-init dispatch. */
    /* Phase 87-02 SELF-01: set enclosing_type_name before resolving the return
     * type annotation so that resolve_type_annotation can resolve is_self_type
     * to the concrete enclosing type instead of emitting E0259. Saved here
     * and restored at exit (below). */
    const char *prev_enclosing_early = ctx->enclosing_type_name;
    ctx->enclosing_type_name = md->type_name;

    /* Phase 33 OQ-02 unblock: register method-level generic params
     * (`func Box.new[T](value: T) -> Box[T]`, `func Box.unwrap[T]() -> *unchecked T`)
     * as in-scope IRON_TYPE_GENERIC_PARAM type symbols BEFORE resolving the
     * return-type and param-type annotations. Standalone `Type.method[T]`
     * declarations parse as IRON_NODE_METHOD_DECL (not FUNC_DECL), so the
     * sibling fix in check_func_decl does NOT cover them. Without this,
     * `Box[T]` / `*unchecked T` emit E0202 "unknown type 'T'", and because
     * box.iron is ALWAYS prepended (check.c:431 / build.c) that single E0202
     * poisoned EVERY compilation (deferred-items 33-01). Mirrors the enum-mono
     * binding pattern (typecheck.c:1309-1330): temp child scope holding the
     * generic-param names, resolve annotations against it, restore. Narrow
     * blast radius — only the annotation-resolution window. */
    Iron_Scope *md_saved_global_scope = ctx->global_scope;
    if (md->generic_param_count > 0 && md->generic_params) {
        Iron_Scope *gen_scope = iron_scope_create(ctx->arena,
            ctx->global_scope, IRON_SCOPE_BLOCK);
        for (int gi = 0; gi < md->generic_param_count; gi++) {
            if (md->generic_params[gi])
                IRON_NODE_ASSERT_KIND(md->generic_params[gi], IRON_NODE_IDENT);
            Iron_Ident *gp = (Iron_Ident *)md->generic_params[gi];
            if (!gp || !gp->name) continue;
            Iron_Symbol *gsym = iron_symbol_create(ctx->arena, gp->name,
                IRON_SYM_TYPE, NULL, (Iron_Span){0, 0, 0, 0, 0});
            gsym->type = generic_parameter_type(ctx->arena, gp);
            iron_scope_define(gen_scope, ctx->arena, gsym);
        }
        ctx->global_scope = gen_scope;
    }

    Iron_Type *ret_type = NULL;
    if (md->is_init && md->type_name) {
        Iron_Symbol *type_sym = iron_scope_lookup(ctx->global_scope, md->type_name);
        if (type_sym && type_sym->sym_kind == IRON_SYM_TYPE && type_sym->type) {
            ret_type = type_sym->type;
        }
    }
    if (!ret_type) {
        if (md->return_type) {
            ret_type = resolve_type_annotation(ctx, md->return_type);
        } else {
            ret_type = iron_type_make_primitive(IRON_TYPE_VOID);
        }
    }
    md->resolved_return_type = ret_type;

    /* Phase 22 READ-06: declaration-site readonly return-type check.
     * Pitfall 2: insertion is BEFORE body-walk; use md->is_readonly directly.
     * Skip init methods (their return type is Self, always compatible). */
    if (md->is_readonly && !md->is_init && ret_type &&
        ret_type->kind != IRON_TYPE_VOID &&
        !is_readonly_compatible_type(ret_type, ctx)) {
        const char *ts = iron_type_to_string(ret_type, ctx->arena);
        char msg[256];
        /* An instance of a generic method is shown as written. */
        const char *mname = md->method_name ? md->method_name : "?";
        const char *pretty = iron_generics_prettify(mname, ctx->arena);
        snprintf(msg, sizeof(msg),
                 "readonly method '%s.%s' return type '%s' is not readonly-compatible",
                 md->type_name ? md->type_name : "?",
                 pretty ? pretty : mname,
                 ts ? ts : "?");
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_READONLY_RETURN_TYPE, md->span, msg,
                       "a readonly method returns only numbers, Bool, enums, fixed structs, [T; N], [T; <=N], tuples and T?: drop `readonly` to return other types");
    }

    /* Resolve param types */
    Iron_Type **param_types = NULL;
    if (md->param_count > 0) {
        param_types = (Iron_Type **)iron_arena_alloc(
            ctx->arena, (size_t)md->param_count * sizeof(Iron_Type *),
            _Alignof(Iron_Type *));
        if (!param_types) { /* HARD-09 REPLACE (typecheck.c:check_method_decl param_types) */ ctx->global_scope = md_saved_global_scope; return; }
    }
    for (int i = 0; i < md->param_count; i++) {
        Iron_Param *p = (Iron_Param *)md->params[i];
        param_types[i] = resolve_type_annotation(ctx, p->type_ann);
        p->resolved_type = param_types[i];
    }

    /* Phase 33 OQ-02: restore the real global scope now that return + param
     * annotation resolution is complete. The method body scope below must
     * chain off the original global scope, not the temporary generic scope. */
    ctx->global_scope = md_saved_global_scope;

    Iron_Type *prev_ret = ctx->current_return_type;
    const char *prev_type_name = ctx->current_method_type;
    const char *prev_try_fn = ctx->try_fn_name;
    bool prev_try_lambda = ctx->try_in_lambda;
    ctx->try_fn_name = md->method_name ? md->method_name : "?";
    ctx->try_in_lambda = false;
    /* NOTE: enclosing_type_name already saved as prev_enclosing_early above
     * and ctx->enclosing_type_name already set to md->type_name. */
    bool prev_in_synth    = ctx->in_synth_accessor;
    bool prev_in_readonly = ctx->in_readonly_method;
    bool prev_in_pure     = ctx->in_pure_method;
    bool prev_in_init     = ctx->in_init_method;
    bool prev_in_drop     = ctx->in_drop_method;
    bool prev_in_copy     = ctx->in_copy_method;
    /* Save the parent unassigned_fields pointer; we swap in a fresh per-init
     * set on init entry and shfree+restore at exit. For non-init methods we
     * leave the parent pointer in place (value is NULL outside inits). */
    InitUnassignedEntry *prev_unassigned = ctx->unassigned_fields;
    ctx->current_return_type   = (ret_type->kind != IRON_TYPE_VOID) ? ret_type : NULL;
    ctx->current_method_type   = md->type_name;
    /* enclosing_type_name already set to md->type_name above (before return type
     * resolution) so Self is available throughout the entire method check. */
    /* Phase 83-02: accessor bodies skip the pub-dispatch rewrite (see
     * typedef comment on TypeCtx.in_synth_accessor). */
    ctx->in_synth_accessor     = md->is_synth_accessor;
    /* Phase 84 MUTTIER-02/03: readonly/pure flag propagation for the body.
     * pure strictly implies readonly for self-write purposes; both flags
     * saved/restored so nested-method walks (should they appear in future
     * grammar) preserve the enclosing tier. */
    ctx->in_readonly_method    = md->is_readonly || md->is_pure;
    ctx->in_pure_method        = md->is_pure;
    /* Phase 85 INIT: enter init body. Populate unassigned_fields with every
     * field on the enclosing ObjectDecl so the definite-assignment analysis
     * can strike them off on `self.<field> = ...` writes and emit E0247 at
     * exit when any remain. */
    ctx->in_init_method        = md->is_init;
    /* Phase 24 DROP-01/06 (Plan 24-02): set drop/copy body flags */
    ctx->in_drop_method        = md->is_drop;
    ctx->in_copy_method        = md->is_copy;
    /* Phase 24 DROP-01: drop body cannot be marked readonly — drop mutates self */
    if (md->is_drop && md->is_readonly) {
        emit_error(ctx, IRON_ERR_DROP_NOT_READONLY, md->span,
                   "drop body cannot be marked 'readonly': drop changes self",
                   "remove `readonly`: a drop body releases what self owns");
    }
    /* An init of a runtime or library stub has its body elsewhere (see
     * check_missing_return_body): it assigns no field here. */
    bool stub_init = md->is_init && md->body && md->body->kind == IRON_NODE_BLOCK &&
                     ((Iron_Block *)md->body)->stmt_count == 0 &&
                     iron_stdlib_origin_is_stub_file(md->span.filename);
    if (md->is_init) {
        ctx->unassigned_fields = NULL;
        sh_new_strdup(ctx->unassigned_fields);
        if (md->type_name && !stub_init) {
            Iron_Symbol *type_sym = iron_scope_lookup(ctx->global_scope, md->type_name);
            if (type_sym && type_sym->sym_kind == IRON_SYM_TYPE &&
                type_sym->decl_node &&
                type_sym->decl_node->kind == IRON_NODE_OBJECT_DECL) {
                Iron_ObjectDecl *od = (Iron_ObjectDecl *)type_sym->decl_node;
                for (int fi = 0; fi < od->field_count; fi++) {
                    Iron_Field *f = (Iron_Field *)od->fields[fi];
                    if (f && f->name) shput(ctx->unassigned_fields, f->name, 1);
                }
            }
        }
    }

    tc_push_scope(ctx, IRON_SCOPE_FUNCTION);

    /* Define 'self' — classic form only. Receiver form has no implicit
     * `self`; the receiver is bound under its declared name via the
     * params[0] entry below. */
    if (md->owner_sym && !md->is_receiver_form) {
        tc_define(ctx, "self", IRON_SYM_VARIABLE, (Iron_Node *)md, md->span,
                  true, md->owner_sym->type);
    }

    for (int i = 0; i < md->param_count; i++) {
        Iron_Param *p = (Iron_Param *)md->params[i];
        tc_define(ctx, p->name, IRON_SYM_PARAM, md->params[i], p->span,
                  p->is_var, param_types[i]);
    }

    if (md->body && md->body->kind == IRON_NODE_BLOCK) {
        Iron_Block *body = (Iron_Block *)md->body;
        check_block_stmts(ctx, body->stmts, body->stmt_count);
    }
    if (!md->is_init) check_missing_return_method(ctx, md);

    tc_pop_scope(ctx);

    /* Phase 85 INIT-06: if init body returned via the natural exit path
     * without filling every field, emit E0247 citing the first remaining
     * unassigned field. Early-return paths already fired E0250 during body
     * traversal — this guard handles the no-return exit case. */
    if (md->is_init && ctx->unassigned_fields &&
        shlen(ctx->unassigned_fields) > 0) {
        const char *first = ctx->unassigned_fields[0].key;
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "init leaves field '%s' unassigned on some exit path",
                 first ? first : "?");
        emit_error(ctx, IRON_ERR_INIT_UNASSIGNED_EXIT, md->span, msg, NULL);
    }
    if (md->is_init && ctx->unassigned_fields) {
        shfree(ctx->unassigned_fields);
    }
    ctx->unassigned_fields   = prev_unassigned;
    ctx->in_init_method      = prev_in_init;
    ctx->in_drop_method      = prev_in_drop;
    ctx->in_copy_method      = prev_in_copy;
    ctx->current_return_type = prev_ret;
    ctx->current_method_type = prev_type_name;
    ctx->try_fn_name         = prev_try_fn;
    ctx->try_in_lambda       = prev_try_lambda;
    ctx->enclosing_type_name  = prev_enclosing_early;
    ctx->in_synth_accessor   = prev_in_synth;
    ctx->in_readonly_method  = prev_in_readonly;
    ctx->in_pure_method      = prev_in_pure;
}

/* ── Interface completeness check ────────────────────────────────────────── */

/* The types resolve_type_annotation knows by name without a declaration. */
static bool is_builtin_type_name(const char *name) {
    static const char *const names[] = {
        "Int", "Int8", "Int16", "Int32", "Int64", "UInt", "UInt8", "UInt16",
        "UInt32", "UInt64", "Float", "Float32", "Float64", "Bool", "String",
        "Void", "Simd", "Mask", "Task", "View", "ViewMut", "Bytes", "Self",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

/* An interface a declaration names outside type annotations: in an
 * object's or patch's `impl` list or as the bound of a generic parameter.
 * A name that is no type, enum or interface is E0202, as in a type
 * annotation (#1536); one private to another file is E0320 (#842).
 * `ThreadSafe` is a bound with no declaration; `impl ThreadSafe` is
 * E0840 from the thread check. */
static void check_interface_name(TypeCtx *ctx, const char *name, Iron_Span span) {
    if (!name || strcmp(name, "ThreadSafe") == 0) return;
    Iron_Symbol *sym = iron_scope_lookup(ctx->global_scope, name);
    if (sym && sym->sym_kind != IRON_SYM_TYPE && sym->sym_kind != IRON_SYM_ENUM &&
        sym->sym_kind != IRON_SYM_INTERFACE)
        sym = NULL;
    if (!sym) {
        if (!is_builtin_type_name(name)) report_unknown_type(ctx, name, span);
        return;
    }
    report_private_interface(ctx, sym, span, false);
}

static void check_generic_bound_names(TypeCtx *ctx, Iron_Node **params, int count) {
    for (int i = 0; i < count; i++) {
        if (!params || !params[i] || params[i]->kind != IRON_NODE_IDENT) continue;
        Iron_Ident *gp = (Iron_Ident *)params[i];
        if (!gp->constraint_name) continue;
        Iron_Span span = gp->span;
        if (gp->constraint_col) {
            uint32_t len = (uint32_t)strlen(gp->constraint_name);
            span = iron_span_make(gp->span.filename, gp->span.line, gp->constraint_col,
                                  gp->span.line, gp->constraint_col + (len ? len - 1 : 0));
        }
        check_interface_name(ctx, gp->constraint_name, span);
    }
}

/* E0264 is a parser diagnostic. Refine its example once the ownership of
 * every field is known, keeping the original diagnostic and its position. */
static void describe_missing_init(TypeCtx *ctx, Iron_ObjectDecl *od) {
    if (od->field_count > 6) return;
    Iron_Diagnostic *diag = NULL;
    for (int i = 0; i < ctx->diags->count; i++) {
        Iron_Diagnostic *d = &ctx->diags->items[i];
        if (d->code == IRON_ERR_V3_NO_INIT && d->span.line == od->missing_init_at.line &&
            d->span.col == od->missing_init_at.col && d->span.filename == od->missing_init_at.filename) {
            diag = d;
            break;
        }
    }
    if (!diag) return;
    Iron_StrBuf params = iron_strbuf_create(64);
    Iron_StrBuf assignments = iron_strbuf_create(64);
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        const char *suffix = iron_init_copy_suffix(f);
        if (!suffix || !f->name || !f->type_ann) goto done;
        const char *type = iron_print_ast(f->type_ann, NULL, ctx->arena);
        iron_strbuf_appendf(&params, "%s%s: %s", i ? ", " : "", f->name, type);
        iron_strbuf_appendf(&assignments, "%s`self.%s = %s%s`", i ? ", " : "",
                            f->name, f->name, suffix);
    }
    Iron_StrBuf help = iron_strbuf_create(128);
    iron_strbuf_appendf(&help, "add `init(%s)` whose body assigns each field (%s)",
                        iron_strbuf_get(&params), iron_strbuf_get(&assignments));
    diag->suggestion = iron_arena_strdup(ctx->arena, iron_strbuf_get(&help), help.len);
    iron_strbuf_free(&help);
done:
    iron_strbuf_free(&assignments);
    iron_strbuf_free(&params);
}

static void check_interface_names(TypeCtx *ctx, Iron_Program *program) {
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        if (decl->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
            check_generic_bound_names(ctx, fd->generic_params, fd->generic_param_count);
            continue;
        }
        if (decl->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
            check_generic_bound_names(ctx, md->generic_params, md->generic_param_count);
            continue;
        }
        if (decl->kind == IRON_NODE_ENUM_DECL) {
            Iron_EnumDecl *ed = (Iron_EnumDecl *)decl;
            check_generic_bound_names(ctx, ed->generic_params, ed->generic_param_count);
            continue;
        }
        if (decl->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
        check_generic_bound_names(ctx, od->generic_params, od->generic_param_count);
        /* The names as written in this declaration. The merge of patch
         * conformance moves a patch's names into its target (past the
         * target's own count) and empties the patch's implements_count;
         * each name is checked where it was written. */
        for (int j = 0; j < od->own_implements_count; j++) {
            if (!od->implements_names || !od->implements_names[j]) continue;
            Iron_Span span = od->implements_spans ? od->implements_spans[j] : od->span;
            check_interface_name(ctx, od->implements_names[j], span);
        }
    }
}

static void check_interface_completeness(TypeCtx *ctx, Iron_Program *program) {
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_OBJECT_DECL) continue;

        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
        if (od->implements_count == 0) continue;

        for (int j = 0; j < od->implements_count; j++) {
            const char *iface_name = od->implements_names[j];
            Iron_Symbol *iface_sym = iron_scope_lookup(ctx->global_scope, iface_name);
            if (!iface_sym || iface_sym->sym_kind != IRON_SYM_INTERFACE) continue;

            /* PROT-03 row 21 (AUDIT-01 M-severity): iface_sym->decl_node may
             * be NULL or a non-INTERFACE_DECL in error-recovery paths; guard
             * then assert kind before the cast so any wrong-kind decl_node
             * aborts in Debug instead of misreading the interface's vtable. */
            if (!iface_sym->decl_node ||
                iface_sym->decl_node->kind != IRON_NODE_INTERFACE_DECL) continue;
            /* HARD-10 REPLACE (audit row typecheck.c:3414):
             * guard above already rejects IRON_NODE_ERROR / non-INTERFACE_DECL;
             * former assert removed — kind check is the authoritative guard. */
            Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)iface_sym->decl_node;
            if (!iface) continue;

            for (int k = 0; k < iface->method_count; k++) {
                Iron_Node *sig_node = iface->method_sigs[k];
                if (!sig_node) continue;

                const char *method_name = NULL;
                if (sig_node->kind == IRON_NODE_FUNC_DECL) {
                    method_name = ((Iron_FuncDecl *)sig_node)->name;
                }
                if (!method_name) continue;

                bool found =
                    iron_method_index_find(tc_methods(ctx), od->name, method_name, NULL) != NULL;

                if (!found) {
                    /* Phase 87-03 IFACE-03: interface methods with a default
                     * body are satisfied by inheritance — skip E0205 when
                     * sig->body != NULL (the implementer inherits the default). */
                    bool has_default_body = false;
                    if (sig_node->kind == IRON_NODE_FUNC_DECL) {
                        has_default_body =
                            (((Iron_FuncDecl *)sig_node)->body != NULL);
                    }
                    if (!has_default_body) {
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "object '%s' implements '%s' but is missing %s '%s'",
                                 od->name, iface_name,
                                 ((Iron_FuncDecl *)sig_node)->is_static
                                     ? "static function" : "method",
                                 method_name);
                        emit_error(ctx, IRON_ERR_MISSING_IFACE_METHOD, od->span, msg, NULL);
                    }
                }
            }
        }
    }
}

/* ── Phase 87 IFACE-02: interface method tier-strengthening (E0257) ─────── */

/* Helper: find a MethodDecl for (type_name, method_name) in program->decls:
 * the first in declaration order, or NULL. This covers both in-object methods and patched methods (which are emitted
 * as top-level MethodDecls with type_name == patch target per Plan 86-01). */
static Iron_MethodDecl *find_method_for_object(TypeCtx *ctx,
                                               const char *type_name,
                                               const char *method_name) {
    return iron_method_index_find(tc_methods(ctx), type_name, method_name, NULL);
}

/* The implementing function must have the interface signature's shape
 * (#455): static where the interface says static, the same parameters
 * (types and `var`) and the same result, with `Self` in the signature
 * standing for the implementing type. Without this a mismatch compiled and
 * failed in the C compiler on the interface's dispatcher. Returns false
 * after reporting. */
static bool check_iface_impl_signature(TypeCtx *ctx, Iron_ObjectDecl *od,
                                       const char *iface_name, Iron_FuncDecl *sig,
                                       Iron_MethodDecl *impl) {
    if (impl->is_iface_default || impl->is_synth_accessor) return true;
    char msg[512];
    if (impl->is_static != sig->is_static) {
        snprintf(msg, sizeof(msg),
                 sig->is_static
                     ? "'%s.%s' implements static function '%s.%s' but is not static"
                     : "'%s.%s' implements method '%s.%s' but is static",
                 od->name, sig->name, iface_name, sig->name);
        emit_error(ctx, IRON_ERR_IFACE_STATIC_MISMATCH, impl->span, msg,
                   sig->is_static ? "declare it `static func`"
                                  : "remove `static`: the interface declares a method");
        return false;
    }
    int off = iron_method_recv_count(impl);
    int n_impl = impl->param_count - off;
    if (n_impl < 0) n_impl = 0;
    const char *saved_enc = ctx->enclosing_type_name;
    ctx->enclosing_type_name = od->name;
    bool ok = true;
    if (n_impl != sig->param_count) {
        snprintf(msg, sizeof(msg),
                 "'%s.%s' takes %d parameter(s) but '%s.%s' declares %d",
                 od->name, sig->name, n_impl, iface_name, sig->name, sig->param_count);
        emit_error(ctx, IRON_ERR_IFACE_SIGNATURE, impl->span, msg,
                   "match the interface's parameter list");
        ok = false;
    }
    for (int i = 0; ok && i < sig->param_count; i++) {
        Iron_Param *sp = (Iron_Param *)sig->params[i];
        Iron_Param *ip = (Iron_Param *)impl->params[i + off];
        if (!sp || !ip || sp->kind != IRON_NODE_PARAM || ip->kind != IRON_NODE_PARAM) continue;
        Iron_Type *st = resolve_type_annotation(ctx, sp->type_ann);
        Iron_Type *it = resolve_type_annotation(ctx, ip->type_ann);
        if (!st || !it || st->kind == IRON_TYPE_ERROR || it->kind == IRON_TYPE_ERROR) continue;
        if (!iron_type_equals(st, it) || sp->is_var != ip->is_var) {
            snprintf(msg, sizeof(msg),
                     "parameter %d of '%s.%s' is '%s%s' but '%s.%s' declares '%s%s'",
                     i + 1, od->name, sig->name, ip->is_var ? "var " : "",
                     iron_type_to_string(it, ctx->arena), iface_name, sig->name,
                     sp->is_var ? "var " : "", iron_type_to_string(st, ctx->arena));
            emit_error(ctx, IRON_ERR_IFACE_SIGNATURE, ip->span, msg,
                       type_ann_mentions_self(sp->type_ann)
                           ? "`Self` in the interface stands for the implementing type"
                           : "use the interface's parameter type");
            ok = false;
        }
    }
    if (ok) {
        Iron_Type *srt = sig->return_type ? resolve_type_annotation(ctx, sig->return_type)
                                          : iron_type_make_primitive(IRON_TYPE_VOID);
        Iron_Type *irt = impl->return_type ? resolve_type_annotation(ctx, impl->return_type)
                                           : iron_type_make_primitive(IRON_TYPE_VOID);
        if (srt && irt && srt->kind != IRON_TYPE_ERROR && irt->kind != IRON_TYPE_ERROR &&
            !iron_type_equals(srt, irt)) {
            snprintf(msg, sizeof(msg), "'%s.%s' returns '%s' but '%s.%s' declares '%s'",
                     od->name, sig->name, iron_type_to_string(irt, ctx->arena),
                     iface_name, sig->name, iron_type_to_string(srt, ctx->arena));
            emit_error(ctx, IRON_ERR_IFACE_SIGNATURE, impl->span, msg,
                       type_ann_mentions_self(sig->return_type)
                           ? "`Self` in the interface stands for the implementing type"
                           : "use the interface's result type");
            ok = false;
        }
    }
    ctx->enclosing_type_name = saved_enc;
    return ok;
}

/* Tier-strengthening scan (IFACE-02).
 * For every object decl with implements_count > 0, for every interface sig:
 *   - Look up the MethodDecl implementing it (in-object or patched).
 *   - If no impl exists AND sig has no default body, Plan 87-02 emits E0258.
 *     This plan only handles the tier-matching concern.
 *   - If impl found, compare tiers:
 *       iface pure     => impl must be pure
 *       iface readonly => impl must be readonly OR pure
 *       iface default  => any impl is OK
 *   - Emit E0257 with a locked message on violation. */
static void check_iface_tier_strengthening(TypeCtx *ctx, Iron_Program *program) {
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_OBJECT_DECL) continue;

        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
        if (od->implements_count == 0) continue;

        for (int j = 0; j < od->implements_count; j++) {
            const char *iface_name = od->implements_names[j];
            if (!iface_name) continue;

            Iron_Symbol *iface_sym = iron_scope_lookup(ctx->global_scope, iface_name);
            if (!iface_sym || iface_sym->sym_kind != IRON_SYM_INTERFACE) continue;
            if (!iface_sym->decl_node ||
                iface_sym->decl_node->kind != IRON_NODE_INTERFACE_DECL) continue;

            Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)iface_sym->decl_node;
            if (!iface) continue;

            for (int k = 0; k < iface->method_count; k++) {
                Iron_Node *sig_node = iface->method_sigs[k];
                if (!sig_node || sig_node->kind != IRON_NODE_FUNC_DECL) continue;
                Iron_FuncDecl *sig = (Iron_FuncDecl *)sig_node;
                if (!sig->name) continue;

                /* Find the MethodDecl implementing this interface method.
                 * Covers in-object AND patched methods (both are top-level
                 * MethodDecl nodes with type_name == od->name per Plan 86). */
                Iron_MethodDecl *impl =
                    find_method_for_object(ctx, od->name, sig->name);

                /* A missing method is reported once, by the conformance
                 * check (E0205); only the tier comparison happens here. */
                if (!impl) continue;

                if (!check_iface_impl_signature(ctx, od, iface_name, sig, impl)) continue;

                /* Tier comparison:
                 *   iface pure     => impl must be pure
                 *   iface readonly => impl must be readonly OR pure
                 *   iface default  => any impl is fine */
                bool ok = true;
                const char *req_tier = "";
                if (sig->is_pure) {
                    ok       = impl->is_pure;
                    req_tier = "pure";
                } else if (sig->is_readonly) {
                    ok       = impl->is_readonly || impl->is_pure;
                    req_tier = "readonly";
                }

                if (!ok) {
                    const char *impl_tier = impl->is_pure     ? "pure"
                                          : impl->is_readonly ? "readonly"
                                          :                     "mutating";
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "interface method '%s.%s' requires %s; "
                             "implementation is %s",
                             iface_name, sig->name, req_tier, impl_tier);
                    const char *msg_copy =
                        iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    if (!msg_copy)
                        iron_oom_abort("typecheck.c:check_iface_tier_strengthening msg");
                    /* Phase 22 READ-07: use READONLY-specific code for clearer spec
                     * tracing. Pure-sig violations CONTINUE to emit
                     * IRON_ERR_IFACE_METHOD_TIER_MISMATCH (257) to preserve Phase 87
                     * fixture compatibility per RESEARCH Pitfall 7. */
                    int diag_code = sig->is_pure
                        ? IRON_ERR_IFACE_METHOD_TIER_MISMATCH   /* Phase 87 baseline; pure-sig case */
                        : IRON_ERR_READONLY_IFACE_CONFORMANCE;  /* Phase 22 READ-07; readonly-sig case */
                    const char *hint = sig->is_pure
                        ? NULL   /* pure-tier hint conventions out of scope */
                        : "mark the implementing method readonly (or pure) to match the interface";
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   diag_code, impl->span, msg_copy, hint);
                }
            }
        }
    }
}

/* B9 soundness fix: validate a top-level val/var initializer against its
 * explicit type annotation. Mirrors the function-local VAL_DECL binding
 * check (types_assignable + int-literal narrowing + the strict-array-
 * literal carve-out). Previously top-level `val g: Int = "hello"` was
 * accepted with zero diagnostics. */
static void check_top_level_binding_init(TypeCtx *ctx, Iron_Type *decl_type,
                                         Iron_Type *init_type,
                                         Iron_Node *type_ann, Iron_Node *init,
                                         Iron_Span decl_span) {
    if (!type_ann || !decl_type || !init || !init_type) return;
    if (decl_type->kind == IRON_TYPE_ERROR ||
        init_type->kind == IRON_TYPE_ERROR)
        return;
    if (is_int_literal_narrowing(decl_type, init_type, init)) {
        /* Narrow literal type to match the declaration (mirror of the
         * local-binding path). */
        ((Iron_IntLit *)init)->resolved_type = decl_type;
        return;
    }
    if (types_assignable(decl_type, init_type)) return;
    if (literal_range_error(ctx, decl_type, init_type, init)) return;
    /* Strict-array-literal carve-out: `val a: [T; N] = [e1..eN]` — the
     * literal infers [T] (dynamic) so types_assignable rejects it, but a
     * matching element count is valid (same carve-out as the local path). */
    if (decl_type->kind == IRON_TYPE_ARRAY && decl_type->array.size >= 0 &&
        !decl_type->array.is_bounded && init->kind == IRON_NODE_ARRAY_LIT) {
        Iron_ArrayLit *al = (Iron_ArrayLit *)init;
        if (al->element_count == decl_type->array.size) {
            /* The literal is this [T; N] value (as for a local binding):
             * left as a dynamic [T], the global's initializer assigned a
             * list to the array (#675). */
            if (array_lit_elems_fit(ctx, decl_type->array.elem, al))
                al->resolved_type = decl_type;
            return;
        }
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "array literal has %d element(s) but '[%s; %d]' requires exactly %d",
                 al->element_count,
                 decl_type->array.elem
                     ? iron_type_to_string(decl_type->array.elem, ctx->arena) : "?",
                 decl_type->array.size, decl_type->array.size);
        emit_error(ctx, IRON_ERR_VEC_STRICT_LENGTH_MISMATCH, init->span, msg,
                   "give exactly N elements, or use a bounded vector [T; <=N] to hold fewer");
        return;
    }
    emit_type_mismatch_maybe_literal(ctx, init->span, decl_type, init_type,
                                     init);
    (void)decl_span;
}

/* ── Entry point ─────────────────────────────────────────────────────────── */

static bool report_big_int_literal(Iron_Visitor *v, Iron_Node *node) {
    if (node->kind != IRON_NODE_INT_LIT) return true;
    Iron_IntLit *n = (Iron_IntLit *)node;
    if (!n->exceeds_int) return true;
    Iron_Type *t = n->resolved_type;
    if (t && (t->kind == IRON_TYPE_UINT64 || t->kind == IRON_TYPE_UINT)) return true;
    char msg[160];
    snprintf(msg, sizeof(msg),
             "literal %s does not fit in Int (-9223372036854775808..9223372036854775807)",
             n->value);
    emit_error((TypeCtx *)v->ctx, IRON_ERR_TYPE_MISMATCH_LITERAL, n->span, msg,
               "a literal above the largest Int needs a UInt64 or UInt context, "
               "e.g. val x: UInt64 = ...");
    n->exceeds_int = false;
    return true;
}

/* Methods of two types whose generated names coincide (#481): a method
 * is named after its type lowercased up to the first underscore, so
 * `A_b.c` and `A.b_c` (or `Ab.m` and `AB.m`) would share one function
 * and lose a body. Reported instead of failing later without a source
 * position. */
static void check_method_name_collisions(TypeCtx *ctx, Iron_Program *program) {
    struct { char *key; Iron_MethodDecl *value; } *seen = NULL;
    sh_new_strdup(seen);
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->type_name || !md->method_name || md->is_array_extension) continue;
        char mn[512];
        snprintf(mn, sizeof(mn), "%s_%s", md->type_name, md->method_name);
        for (int ci = 0; mn[ci] && mn[ci] != '_'; ci++)
            if (mn[ci] >= 'A' && mn[ci] <= 'Z') mn[ci] = (char)(mn[ci] + ('a' - 'A'));
        ptrdiff_t at = shgeti(seen, mn);
        if (at < 0) { shput(seen, mn, md); continue; }
        Iron_MethodDecl *prev = seen[at].value;
        if (strcmp(prev->type_name, md->type_name) == 0) continue;
        char msg[600];
        snprintf(msg, sizeof(msg),
                 "methods '%s.%s' and '%s.%s' have the same generated name '%s'",
                 prev->type_name, prev->method_name, md->type_name, md->method_name, mn);
        emit_error(ctx, IRON_ERR_DUPLICATE_DECL, md->span, msg,
                   "rename one of the methods or types");
    }
    shfree(seen);
}

/* A lambda that leaves out its types, alone or inside a tuple literal, an
 * enum payload or an `rc`: the argument shapes that wait for the parameter
 * type (arg_waits_for_param). */
static bool holds_waiting_lambda(const Iron_Node *n) {
    if (!n) return false;
    if (lambda_omits_types(n)) return true;
    if (n->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *al = (const Iron_ArrayLit *)n;
        for (int i = 0; i < al->element_count; i++)
            if (holds_waiting_lambda(al->elements[i])) return true;
        return false;
    }
    if (n->kind == IRON_NODE_ENUM_CONSTRUCT) {
        const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)n;
        for (int i = 0; ec->args && i < ec->arg_count; i++)
            if (holds_waiting_lambda(ec->args[i])) return true;
        return false;
    }
    if (n->kind == IRON_NODE_RC) return holds_waiting_lambda(((const Iron_RcExpr *)n)->inner);
    return false;
}

static bool forget_waiting_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    if (n && holds_waiting_lambda(n)) ((Iron_ExprNode *)n)->resolved_type = NULL;
    /* A method call argument that waits for its parameter type (a plain
     * list literal, `shared [..]`, `weak null`) is checked only while it
     * has no type: kept from the previous round, what it holds was not
     * checked again, and a value typed before a generic instance existed
     * (`s.cnt([D1(m.take())])` with m: Map[String, shared [String]])
     * stayed unresolved and the C called Iron_unknown_take (#1266). */
    if (n && n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        for (int i = 0; i < mc->arg_count; i++) {
            Iron_Node *a = mc->args[i];
            if (is_plain_list_literal(a) || value_takes_expected_type(a))
                ((Iron_ExprNode *)a)->resolved_type = NULL;
        }
    }
    return true;
}

/* Each round of generic instantiation checks the same AST again. A
 * lambda that leaves out its types is typed against the parameter it is
 * passed to, and a method call types it only while it has no type yet:
 * kept from the previous round, its body was not checked again, so a
 * generic call in it (`xs[1].visit(func() { change(xs) })`) never named
 * the instance cloned after that round and the C called the template
 * (#1200). The same holds for the other method arguments that wait for
 * their parameter type. Forget those types so every round checks them as
 * the first one did. */
static void forget_waiting_lambda_types(Iron_Program *program) {
    Iron_Visitor vis = { .ctx = NULL, .visit_node = forget_waiting_lambda_visit,
                         .post_visit = NULL };
    iron_ast_walk((Iron_Node *)program, &vis);
}

/* Use the same root as resolution, including for direct global lookups
 * (e.g. deciding whether a call is a constructor). */
static void enter_decl(TypeCtx *ctx, Iron_Scope *global, Iron_Node *decl) {
    ctx->global_scope = ctx->current_scope = iron_decl_scope(global, decl, ctx->arena);
}

void iron_typecheck(Iron_Program *program, Iron_Scope *global_scope,
                    Iron_Arena *arena, Iron_DiagList *diags,
                    const _Atomic bool *cancel_flag) {
    if (!program || !global_scope) return;
    /* HARD-05: pre-entry cancel check. */
    if (iron_cancel_requested(cancel_flag)) return;

    forget_waiting_lambda_types(program);

    /* Zero-initialize the whole context FIRST, then set fields explicitly.
     * The field-by-field initialization below historically missed
     * `in_arena_block_depth` (ARENA-08 E0301 driver): left as uninitialized
     * stack garbage it reads nonzero under optimized (Release) builds, so a
     * top-level `rc`/`weak rc` allocation with NO enclosing `in arena {}`
     * falsely trips E0301 "rc cannot be allocated in an arena". Debug builds
     * happened to zero the slot, hiding it; the rc/weak-policy corpus never
     * caught it because those fixtures did not compile before this branch.
     * The `= {0}` makes every field default to zero so no future field
     * addition can reintroduce this class of bug. */
    TypeCtx ctx = {0};
    ctx.arena               = arena;
    ctx.diags               = diags;
    ctx.global_scope        = global_scope;
    ctx.program_scope       = global_scope;
    ctx.current_scope       = global_scope;
    ctx.current_return_type = NULL;
    ctx.current_method_type = NULL;
    ctx.enclosing_type_name = NULL;
    ctx.in_synth_accessor   = false;
    ctx.in_readonly_method  = false;
    ctx.in_pure_method      = false;
    ctx.in_init_method      = false;
    ctx.in_drop_method      = false;
    ctx.in_copy_method      = false;
    ctx.cur_assign_target   = NULL;
    ctx.unassigned_fields   = NULL;
    ctx.narrowed            = NULL;
    ctx.program             = program;
    ctx.mono_registry       = NULL;
    ctx.cancel_flag         = cancel_flag;
    sh_new_strdup(ctx.narrowed);
    sh_new_strdup(ctx.mono_registry);

    /* 2026-07 remediation (module globals): the top-level val/var binding
     * loop used to run HERE — before the enum-payload and function/method
     * signature pre-passes. An initializer that CALLS a function therefore
     * saw a typeless callee symbol and inferred `<error>` for the binding
     * (visible as `*` address-printing when the global was interpolated).
     * The loop now runs AFTER both pre-passes (below) — still before any
     * function body is checked, preserving the original guarantee that
     * bodies see resolved global types. */

    /* Pre-pass: populate variant_payload_types for ADT enums.
     * Must run before function bodies reference IRON_NODE_ENUM_CONSTRUCT or
     * IRON_NODE_MATCH so that variant type information is available. */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_ENUM_DECL) continue;
        Iron_EnumDecl *ed = (Iron_EnumDecl *)decl;
        if (!ed->has_payloads) continue;
        if (ed->generic_param_count > 0) continue; /* monomorphized in resolve_type_annotation */
        enter_decl(&ctx, global_scope, decl);
        /* Look up the enum's type (registered by resolver in global scope) */
        Iron_Symbol *esym = iron_scope_lookup(ctx.global_scope, ed->name);
        if (!esym || !esym->type || esym->type->kind != IRON_TYPE_ENUM) continue;
        Iron_Type *ty = esym->type;
        /* A second declaration of the name (E0201) does not own the type:
         * filling the type's arrays from its variants sized them for the
         * wrong enum, and a construct of the first one read past them. */
        if (ty->enu.decl != ed) continue;
        /* Allocate outer array of Iron_Type** pointers */
        Iron_Type ***vpt = iron_arena_alloc(ctx.arena,
            sizeof(Iron_Type **) * (size_t)ed->variant_count, _Alignof(Iron_Type **));
        if (!vpt) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck enum vpt) */ return; }
        memset(vpt, 0, sizeof(Iron_Type **) * (size_t)ed->variant_count);
        ty->enu.variant_payload_types = vpt;
        /* Allocate payload_is_boxed parallel structure on the type */
        bool **pib_ty = iron_arena_alloc(ctx.arena,
            sizeof(bool *) * (size_t)ed->variant_count, _Alignof(bool *));
        if (!pib_ty) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck enum pib_ty) */ return; }
        memset(pib_ty, 0, sizeof(bool *) * (size_t)ed->variant_count);
        ty->enu.payload_is_boxed = pib_ty;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            if (ev->payload_count == 0) {
                vpt[j] = NULL;
                continue;
            }
            Iron_Type **row = iron_arena_alloc(ctx.arena,
                sizeof(Iron_Type *) * (size_t)ev->payload_count, _Alignof(Iron_Type *));
            if (!row) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck enum vpt row) */ return; }
            /* Allocate boxing flags for this variant */
            ev->payload_is_boxed = iron_arena_alloc(ctx.arena,
                sizeof(bool) * (size_t)ev->payload_count, _Alignof(bool));
            if (!ev->payload_is_boxed) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck enum ev payload_is_boxed) */ return; }
            memset(ev->payload_is_boxed, 0, sizeof(bool) * (size_t)ev->payload_count);
            bool *pib_row = iron_arena_alloc(ctx.arena,
                sizeof(bool) * (size_t)ev->payload_count, _Alignof(bool));
            if (!pib_row) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck enum pib_row) */ return; }
            memset(pib_row, 0, sizeof(bool) * (size_t)ev->payload_count);
            for (int k = 0; k < ev->payload_count; k++) {
                row[k] = resolve_type_annotation(&ctx, ev->payload_type_anns[k]);
                /* Mark boxed if payload type is the same enum type (recursive) */
                ev->payload_is_boxed[k] = iron_type_equals(row[k], ty);
                pib_row[k] = ev->payload_is_boxed[k];
            }
            vpt[j] = row;
            pib_ty[j] = pib_row;
        }
    }

    /* Pre-pass: build function/method type signatures and set them in the
     * symbol table BEFORE checking bodies.  This enables mutual recursion
     * (e.g. is_even calls is_odd and vice-versa) by ensuring every function
     * symbol already has its type when referenced as a callee. */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        enter_decl(&ctx, global_scope, decl);
        if (decl->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
            /* Phase 33 OQ-02 unblock: register func-level generic params in a
             * temporary child scope so `Box[T]` / `*unchecked T` annotations
             * resolve here in the signature pre-pass (not just in
             * check_func_decl). Without it, box.iron's prepended generic
             * methods emit E0202 in THIS loop, poisoning every compilation.
             * Mirrors the enum-mono binding pattern (typecheck.c:1309). */
            Iron_Scope *pp_saved = ctx.global_scope;
            if (fd->generic_param_count > 0 && fd->generic_params) {
                Iron_Scope *gs = iron_scope_create(ctx.arena, ctx.global_scope,
                                                   IRON_SCOPE_BLOCK);
                for (int gi = 0; gi < fd->generic_param_count; gi++) {
                    if (fd->generic_params[gi])
                        IRON_NODE_ASSERT_KIND(fd->generic_params[gi], IRON_NODE_IDENT);
                    Iron_Ident *gp = (Iron_Ident *)fd->generic_params[gi];
                    if (!gp || !gp->name) continue;
                    Iron_Symbol *gsym = iron_symbol_create(ctx.arena, gp->name,
                        IRON_SYM_TYPE, NULL, (Iron_Span){0, 0, 0, 0, 0});
                    gsym->type = generic_parameter_type(ctx.arena, gp);
                    iron_scope_define(gs, ctx.arena, gsym);
                }
                ctx.global_scope = gs;
            }
            Iron_Type *ret_type = fd->return_type
                ? resolve_type_annotation(&ctx, fd->return_type)
                : iron_type_make_primitive(IRON_TYPE_VOID);
            if (!fd->resolved_return_type || stale_signature_type(fd->resolved_return_type, 0))
                fd->resolved_return_type = ret_type;
            Iron_Type **param_types = NULL;
            if (fd->param_count > 0) {
                param_types = (Iron_Type **)iron_arena_alloc(
                    ctx.arena, (size_t)fd->param_count * sizeof(Iron_Type *),
                    _Alignof(Iron_Type *));
                if (!param_types) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck FUNC_DECL param_types) */ return; }
                for (int j = 0; j < fd->param_count; j++) {
                    Iron_Param *p = (Iron_Param *)fd->params[j];
                    param_types[j] = resolve_type_annotation(&ctx, p->type_ann);
                }
            }
            ctx.global_scope = pp_saved;  /* Phase 33 OQ-02: restore */
            Iron_Type *func_type = iron_type_make_func(ctx.arena, param_types,
                                                        fd->param_count, ret_type);
            Iron_Symbol *sym = iron_scope_lookup(ctx.global_scope, fd->name);
            if (can_set_global_type(&ctx, sym, decl)) sym->type = func_type;
        } else if (decl->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
            /* Skip symbol-type resolution for array extension methods: their
             * generic params (T, U) are not real types in the global scope.
             * Call-site type resolution is handled by resolve_array_ext_method. */
            if (md->is_array_extension) continue;
            if (iron_generics_is_template(tc_objects(&ctx), decl)) continue;
            /* Phase 87-02 SELF-01: set enclosing_type_name so that a method
             * return annotation of `Self` resolves correctly (and does not
             * trigger E0259) during this pre-pass signature building step. */
            ctx.enclosing_type_name = md->type_name;
            /* Phase 33 OQ-02 unblock: register method-level generic params
             * (`func Box.unwrap[T]() -> *unchecked T`) so the return + param
             * annotations resolve in this pre-pass. This is the site that was
             * still emitting E0202 for parameterless generic methods like
             * unwrap (whose `[T]` only appears in the return type). */
            Iron_Scope *pp_md_saved = ctx.global_scope;
            if (md->generic_param_count > 0 && md->generic_params) {
                Iron_Scope *gs = iron_scope_create(ctx.arena, ctx.global_scope,
                                                   IRON_SCOPE_BLOCK);
                for (int gi = 0; gi < md->generic_param_count; gi++) {
                    if (md->generic_params[gi])
                        IRON_NODE_ASSERT_KIND(md->generic_params[gi], IRON_NODE_IDENT);
                    Iron_Ident *gp = (Iron_Ident *)md->generic_params[gi];
                    if (!gp || !gp->name) continue;
                    Iron_Symbol *gsym = iron_symbol_create(ctx.arena, gp->name,
                        IRON_SYM_TYPE, NULL, (Iron_Span){0, 0, 0, 0, 0});
                    gsym->type = generic_parameter_type(ctx.arena, gp);
                    iron_scope_define(gs, ctx.arena, gsym);
                }
                ctx.global_scope = gs;
            }
            Iron_Type *ret_type = md->return_type
                ? resolve_type_annotation(&ctx, md->return_type)
                : iron_type_make_primitive(IRON_TYPE_VOID);
            /* Known before any body is checked: a call to a method declared
             * later in the file (or in a later file) used to be typed Void. */
            if (!md->resolved_return_type || stale_signature_type(md->resolved_return_type, 0))
                md->resolved_return_type = ret_type;
            /* Method signatures are looked up by mangled name (type_method).
             * Phase 33 OQ-02: lookup runs against the REAL global scope, but
             * param-annotation resolution below stays under the generic scope
             * so `value: T` resolves; restore after the param loop. */
            char mangled[256];
            snprintf(mangled, sizeof(mangled), "%s_%s", md->type_name, md->method_name);
            Iron_Symbol *sym = iron_scope_lookup(pp_md_saved, mangled);
            if (sym && !sym->type) {
                Iron_Type **param_types = NULL;
                int pc = md->param_count;
                if (pc > 0) {
                    param_types = (Iron_Type **)iron_arena_alloc(
                        ctx.arena, (size_t)pc * sizeof(Iron_Type *),
                        _Alignof(Iron_Type *));
                    if (!param_types) { /* HARD-09 REPLACE (typecheck.c:iron_typecheck METHOD_DECL param_types) */ ctx.global_scope = pp_md_saved; return; }
                    for (int j = 0; j < pc; j++) {
                        Iron_Param *p = (Iron_Param *)md->params[j];
                        param_types[j] = resolve_type_annotation(&ctx, p->type_ann);
                    }
                }
                sym->type = iron_type_make_func(ctx.arena, param_types, pc, ret_type);
            }
            /* Restored after the parameters too: `o: Self` names the type. */
            ctx.enclosing_type_name = NULL;
            ctx.global_scope = pp_md_saved;  /* Phase 33 OQ-02: restore */
        } else if (decl->kind == IRON_NODE_INTERFACE_DECL) {
            /* An interface method's parameter types, for the dispatcher the
             * C emitter writes: from the annotation's bare name it typed a
             * `String?` parameter Iron_String. `Self` is left to the
             * annotation path. */
            Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)decl;
            for (int k = 0; k < iface->method_count; k++) {
                Iron_Node *sn = iface->method_sigs[k];
                if (!sn || sn->kind != IRON_NODE_FUNC_DECL) continue;
                Iron_FuncDecl *sig = (Iron_FuncDecl *)sn;
                for (int j = 0; j < sig->param_count; j++) {
                    Iron_Param *p = (Iron_Param *)sig->params[j];
                    if (!p || p->resolved_type || !p->type_ann ||
                        p->type_ann->kind != IRON_NODE_TYPE_ANNOTATION) continue;
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)p->type_ann;
                    (void)ta;
                    if (iron_type_ann_mentions_self(p->type_ann)) continue;
                    /* Kept only once every part is resolved: a generic
                     * instance inside (`[Mb[Gb[Bool]]]`) may exist only from
                     * a later round, and a type kept with an error part in
                     * it named Iron_List_Iron_Mb__error_ (#1243). */
                    Iron_Type *pt = resolve_type_annotation(&ctx, p->type_ann);
                    if (pt && !type_mentions_error(pt, 0)) p->resolved_type = pt;
                }
                /* The return type too: a function or pointer type has no
                 * annotation name, and the dispatcher returned Iron_func
                 * or Iron_. */
                if (!sig->resolved_return_type && sig->return_type &&
                    sig->return_type->kind == IRON_NODE_TYPE_ANNOTATION) {
                    Iron_TypeAnnotation *ra = (Iron_TypeAnnotation *)sig->return_type;
                    if (!ra->is_self_type && !(ra->name && strcmp(ra->name, "Self") == 0)) {
                        Iron_Type *rt = resolve_type_annotation(&ctx, sig->return_type);
                        if (rt && !type_mentions_error(rt, 0)) sig->resolved_return_type = rt;
                    }
                }
            }
        }
    }

    /* Check top-level val/var declarations so their init expressions have
     * resolved_type set before function bodies reference them.
     * The resolver already defined these symbols (with type=NULL).
     * We type-check the init and update the existing symbol's type.
     * 2026-07 remediation (module globals): runs after the enum-payload and
     * function/method signature pre-passes so an impure initializer that
     * calls a user function resolves the call's return type instead of
     * inferring `<error>` (see the note at the loop's former position). */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;

        if (decl->kind == IRON_NODE_VAL_DECL) {
            enter_decl(&ctx, global_scope, decl);
            Iron_ValDecl *vd = (Iron_ValDecl *)decl;
            /* The annotation is the initializer's expected type, as for a
             * local binding: an empty list takes its element type, and a
             * fixed-array or bounded-vector literal keeps that layout
             * instead of becoming a list (#675). */
            int errs_before = ctx.diags->error_count;
            Iron_Type *ann_type = vd->type_ann
                ? resolve_type_annotation(&ctx, vd->type_ann) : NULL;
            Iron_Type *init_type = NULL;
            if (vd->init) init_type = check_expected(&ctx, &vd->init, ann_type, vd->name, false);
            if (ann_type && init_type && vd->init)
                init_type = type_bounded_vector_literal(&ctx, ann_type, init_type, vd->init);
            Iron_Type *decl_type = vd->type_ann ? ann_type
                : binding_type_complete(&ctx, init_type, vd->span, "val", vd->name,
                                        vd->binding_count > 0 ? vd : NULL, errs_before);
            vd->declared_type = decl_type;
            /* B9 soundness fix: check the initializer against an explicit
             * annotation (mirrors the function-local VAL_DECL binding check;
             * previously `val g: Int = "hello"` at top level passed). */
            check_top_level_binding_init(&ctx, decl_type, init_type,
                                         vd->type_ann, vd->init, vd->span);
            /* A destructuring `val (a, b) = e`: each name's global takes
             * its component. */
            if (vd->binding_count > 0) {
                vd->declared_type = define_destructured(&ctx, vd, decl_type, true);
                continue;
            }
            /* Update the resolver's existing symbol with the resolved type */
            Iron_Symbol *sym = vd->name
                ? iron_scope_lookup(ctx.global_scope, vd->name) : NULL;
            if (can_set_global_type(&ctx, sym, decl)) sym->type = decl_type;
        } else if (decl->kind == IRON_NODE_VAR_DECL) {
            enter_decl(&ctx, global_scope, decl);
            Iron_VarDecl *vd = (Iron_VarDecl *)decl;
            /* The annotation is the initializer's expected type, as for a
             * local binding: an empty list takes its element type, and a
             * fixed-array or bounded-vector literal keeps that layout
             * instead of becoming a list (#675). */
            int errs_before = ctx.diags->error_count;
            Iron_Type *ann_type = vd->type_ann
                ? resolve_type_annotation(&ctx, vd->type_ann) : NULL;
            Iron_Type *init_type = NULL;
            if (vd->init) init_type = check_expected(&ctx, &vd->init, ann_type, vd->name, false);
            if (ann_type && init_type && vd->init)
                init_type = type_bounded_vector_literal(&ctx, ann_type, init_type, vd->init);
            Iron_Type *decl_type = vd->type_ann ? ann_type
                : binding_type_complete(&ctx, init_type, vd->span, "var", vd->name,
                                        NULL, errs_before);
            vd->declared_type = decl_type;
            /* B9 soundness fix: same annotation-vs-initializer check. */
            check_top_level_binding_init(&ctx, decl_type, init_type,
                                         vd->type_ann, vd->init, vd->span);
            /* Update the resolver's existing symbol with the resolved type */
            Iron_Symbol *sym = vd->name
                ? iron_scope_lookup(ctx.global_scope, vd->name) : NULL;
            if (can_set_global_type(&ctx, sym, decl)) sym->type = decl_type;
        }
    }
    enter_decl(&ctx, global_scope, NULL);

    /* Phase 86 PATCH-03/06: cross-patch + patch-vs-in-object collision
     * scan. Build the program-global patch registry on the same global
     * scope resolve used, then per-target gather (a) in-object method
     * names on the corresponding ObjectDecl + (b) names contributed by
     * every patch entry. Duplicate names across (a)+(b) or across
     * multiple patch entries emit IRON_ERR_PATCH_CONFLICT at the LATER
     * declaration site. Method name equality is sufficient for Phase 86
     * (generics deferred; signature-tuple dispatch is a Phase 87 IFACE
     * + SELF concern).
     *
     * The registry is built AFTER resolve but before body typechecking
     * so E0255 fires ahead of any dispatch resolution — matches the
     * user expectation that conflicts are a compile-time structural
     * error, not a dispatch ambiguity. */
    Iron_TypePatchRegistry *patch_registry =
        iron_type_patch_registry_build(program, global_scope, arena, diags);
    if (patch_registry) {
        /* Collect the set of target names already seen so we scan each
         * target at most once even when multiple patch entries target it. */
        for (int i = 0; i < program->decl_count; i++) {
            Iron_Node *d = program->decls[i];
            if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
            if (iron_generics_is_template(tc_objects(&ctx), d)) continue;
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
            if (!od->is_patch) continue;
            const char *target = od->target_type_name
                                 ? od->target_type_name : od->name;
            if (!target) continue;

            /* De-dup: scan each target once, at its first patch. */
            int pn = 0;
            Iron_ObjectDecl **tpatches = iron_method_index_patches(tc_methods(&ctx), target, &pn);
            if (pn > 0 && tpatches[0] != od) continue;

            /* Gather names. Each entry: (name, decl-pointer-for-diagnostic-site). */
            typedef struct {
                const char      *name;
                Iron_MethodDecl *md;
            } NameRef;
            NameRef *names = NULL;

            /* (a) in-object methods: find the ObjectDecl for `target` and
             * collect every MethodDecl in program->decls whose
             * type_name==target AND is NOT contributed by a patch (i.e.
             * not in the registry's entries). Simpler approach: consider
             * every top-level MethodDecl with type_name==target as the
             * unified set, then detect duplicates by walking that set —
             * naturally covers patch-vs-patch AND patch-vs-in-object. */
            int tmn = 0;
            Iron_MethodDecl **tms = iron_method_index_type_methods(tc_methods(&ctx), target, &tmn);
            for (int mi = 0; mi < tmn; mi++) {
                NameRef nr = { .name = tms[mi]->method_name, .md = tms[mi] };
                arrput(names, nr);
            }

            /* Detect duplicates. Emit at the LATER decl site; cite the
             * target and conflicting name. Each pair (a, b) with a < b
             * and one name is reported, in the order of a then b. */
            for (ptrdiff_t a = 0; a < arrlen(names); a++) {
                int same_n = 0;
                iron_method_index_methods(tc_methods(&ctx), target, names[a].name, &same_n);
                if (same_n < 2) continue;
                for (ptrdiff_t b = a + 1; b < arrlen(names); b++) {
                    if (strcmp(names[a].name, names[b].name) != 0) continue;
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "conflicting patch definitions for '%s.%s'",
                             target, names[a].name);
                    const char *msg_copy = iron_arena_strdup(arena, msg, strlen(msg));
                    if (!msg_copy) iron_oom_abort("typecheck.c:patch conflict msg");
                    iron_diag_emit(diags, arena, IRON_DIAG_ERROR,
                                   IRON_ERR_PATCH_CONFLICT,
                                   names[b].md->span,
                                   msg_copy, NULL);
                }
            }
            arrfree(names);
        }
    }

    /* Phase 24 DROP-01/06 (Plan 24-02): duplicate drop/copy block detection +
     * compute_has_user_copy_transitive cache warming for all object types.
     * Runs before method body typecheck so cache is populated for codegen use. */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_OBJECT_DECL) continue;
        if (iron_generics_is_template(tc_objects(&ctx), decl)) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;

        /* Two methods (or static functions) of the same name in one object
         * body reached lowering as two C functions of one name ("function
         * body is NULL", #673). A type with patches is covered by the
         * patch conflict scan above. */
        if (!od->is_patch && od->name) {
            int pn = 0;
            iron_method_index_patches(tc_methods(&ctx), od->name, &pn);
            bool has_patch = pn > 0;
            int tmn = 0;
            Iron_MethodDecl **tms = iron_method_index_type_methods(tc_methods(&ctx), od->name, &tmn);
            for (int ma = 0; ma < tmn && !has_patch; ma++) {
                Iron_MethodDecl *a = tms[ma];
                if (a->is_init || a->is_drop || a->is_copy || a->is_synth_accessor ||
                    a->is_iface_default)
                    continue;
                /* Later declarations of the same name come after a in
                 * this list too (both are in declaration order). */
                int sn = 0;
                Iron_MethodDecl **same =
                    iron_method_index_methods(tc_methods(&ctx), od->name, a->method_name, &sn);
                int at = 0;
                while (at < sn && same[at] != a) at++;
                for (int mb = at + 1; mb < sn; mb++) {
                    Iron_MethodDecl *b = same[mb];
                    if (b->is_init || b->is_drop || b->is_copy || b->is_synth_accessor ||
                        b->is_iface_default)
                        continue;
                    char msg[256];
                    snprintf(msg, sizeof(msg), "'%s' declares '%s' twice", od->name,
                             a->method_name);
                    emit_error(&ctx, IRON_ERR_DUPLICATE_DECL, b->span, msg,
                               "methods and static functions cannot be overloaded: "
                               "rename one of them");
                    break;
                }
            }
        }

        /* Duplicate drop/copy detection.
         * Methods are NOT stored on Iron_ObjectDecl (Plan 86 layout) — scan
         * program->decls for IRON_NODE_METHOD_DECL nodes whose type_name == od->name. */
        int drop_count = 0, copy_count = 0;
        int own_n = 0;
        Iron_MethodDecl **own = iron_method_index_type_methods(tc_methods(&ctx), od->name, &own_n);
        for (int mi = 0; mi < own_n; mi++) {
            Iron_MethodDecl *m = own[mi];
            if (m->is_drop) {
                if (drop_count > 0) {
                    emit_error(&ctx, IRON_ERR_DROP_DUPLICATE, m->span,
                               "duplicate drop block — at most one drop per object",
                               "merge the drop blocks into one");
                }
                drop_count++;
            }
            if (m->is_copy) {
                if (copy_count > 0) {
                    emit_error(&ctx, IRON_ERR_COPY_DUPLICATE, m->span,
                               "duplicate copy block — at most one copy per object",
                               "merge the copy blocks into one");
                }
                copy_count++;
            }
        }

        /* Warm the user-copy transitivity cache for this type */
        Iron_Symbol *type_sym = iron_scope_lookup(ctx.global_scope, od->name);
        if (type_sym && type_sym->decl_node == decl && type_sym->type) {
            compute_has_user_copy_transitive(type_sym->type, &ctx);
        }
    }

    /* Record each field's resolved type for struct emission. */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (od->is_patch) continue;
        enter_decl(&ctx, global_scope, d);
        Iron_Scope *outer = ctx.global_scope;
        if (iron_generics_is_template(tc_objects(&ctx), d)) {
            if (!od->is_threadsafe && !iron_thread_interface(od, outer)) continue;
            ctx.global_scope = iron_scope_create(arena, outer, IRON_SCOPE_BLOCK);
            for (int k = 0; k < od->generic_param_count; k++) {
                Iron_Ident *gp = (Iron_Ident *)od->generic_params[k];
                Iron_Symbol *sym = iron_symbol_create(arena, gp->name, IRON_SYM_TYPE, NULL, gp->span);
                sym->type = generic_parameter_type(arena, gp);
                iron_scope_define(ctx.global_scope, arena, sym);
            }
        }
        for (int fi = 0; fi < od->field_count; fi++) {
            Iron_Field *f = (Iron_Field *)od->fields[fi];
            /* (An ERROR from an earlier round names a generic instance
             * that did not exist yet, also inside a tuple or a list: resolve
             * again.) */
            if (f && f->type_ann &&
                (!f->resolved_type || stale_signature_type(f->resolved_type, 0)))
                f->resolved_type = resolve_type_annotation(&ctx, f->type_ann);
        }
        ctx.global_scope = outer;
    }

    enter_decl(&ctx, global_scope, NULL);
    /* Forward references and fields of aggregate types are resolved now. */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (decl && decl->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
            if (od->missing_init_at.line) describe_missing_init(&ctx, od);
        }
    }

    /* E0223: types that contain themselves by value (#1251). */
    CycWalk cyc = { .ctx = &ctx };
    sh_new_strdup(cyc.nodes);
    check_by_value_cycles(&cyc, program);
    iron_thread_check_declarations(program, global_scope, arena, diags);

    /* Check all func and method decls (generic templates are checked
     * through their instances) */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        enter_decl(&ctx, global_scope, decl);
        if (iron_generics_is_template(tc_objects(&ctx), decl)) {
            if (decl->kind == IRON_NODE_FUNC_DECL) {
                Iron_FuncDecl *tfd = (Iron_FuncDecl *)decl;
                check_template_static_calls(&ctx, tfd->generic_params,
                                            tfd->generic_param_count, tfd->body);
            } else if (decl->kind == IRON_NODE_METHOD_DECL) {
                Iron_MethodDecl *tmd = (Iron_MethodDecl *)decl;
                check_template_static_calls(&ctx, tmd->generic_params,
                                            tmd->generic_param_count, tmd->body);
                /* A static function of a generic object has no value to
                 * fix the type arguments, and `Box[Int].f()` is not an
                 * expression. */
                Iron_Symbol *ots = tmd->is_static && tmd->type_name &&
                                   !decl_in_stdlib_prelude(program, decl)
                    ? iron_scope_lookup(ctx.global_scope, tmd->type_name) : NULL;
                if (ots && ots->decl_node && ots->decl_node->kind == IRON_NODE_OBJECT_DECL &&
                    ((Iron_ObjectDecl *)ots->decl_node)->generic_param_count > 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "static function '%s' of generic object '%s' is not supported",
                             tmd->method_name ? tmd->method_name : "?", tmd->type_name);
                    emit_error(&ctx, IRON_ERR_TIER_MODIFIER_PLACEMENT, tmd->span, msg,
                               "write a top-level generic function, or a named init");
                }
            }
            continue;
        }

        if (decl->kind == IRON_NODE_FUNC_DECL) {
            ctx.body_file = decl->span.filename;
            ctx.body_span = decl->span;
            check_func_decl(&ctx, (Iron_FuncDecl *)decl);
            ctx.body_file = NULL;
        } else if (decl->kind == IRON_NODE_METHOD_DECL) {
            check_method_decl(&ctx, (Iron_MethodDecl *)decl);
        }
    }

    enter_decl(&ctx, global_scope, NULL);
    /* Phase 86: release the patch registry. MethodDecl * elements inside
     * are arena-shared; the registry itself is heap-owned via stb_ds.
     * Must run before arena teardown but after method-body typechecking
     * so any future call-site consumers can still look up patched
     * members via iron_type_patch_lookup within this function. */
    iron_type_patch_registry_free(patch_registry);

    /* Interface completeness */
    check_interface_names(&ctx, program);
    check_interface_completeness(&ctx, program);

    /* Phase 87 IFACE-02: tier-strengthening scan. Runs after method bodies
     * are typechecked so is_readonly/is_pure on MethodDecl nodes are confirmed
     * by parse-time assignment (Plan 84-01). Emits E0257 for every (object,
     * iface) pair where an implementation method's tier is weaker than its
     * corresponding interface signature tier. */
    check_iface_tier_strengthening(&ctx, program);

    check_method_name_collisions(&ctx, program);

    check_by_value_cycles_late(&cyc);

    shfree(ctx.narrowed);
    arrfree(ctx.narrow_kills);
    /* FIX-03 / AUDIT-04 §2: explicit shfree of the mono_registry stb_ds
     * string-keyed hashmap. Pre-Phase-67 the registry was shput-filled in
     * resolve_type_annotation (lines ~737, ~2408) but never freed — every
     * compilation unit leaked the map plus all strdup'd mangled-name keys
     * (sh_new_strdup was called at line ~3471 above). The map's VALUES are
     * arena-allocated Iron_Type*, which the parser arena reclaims later,
     * but the stb_ds backing buffer and the strdup'd keys are heap, and
     * they outlived every consumer in the pre-67-07 codebase. This shfree
     * closes that leak; paired with narrowed above it
     * now runs immediately after every consumer of mono_registry has
     * completed (check_func_decl / check_method_decl / check_interface_
     * completeness are the only readers per grep at 715/2386). */
    shfree(ctx.mono_registry);

    /* A literal above the largest Int that never took UInt64 or UInt. */
    {
        Iron_Visitor bv = { .ctx = &ctx, .visit_node = report_big_int_literal, .post_visit = NULL };
        iron_ast_walk((Iron_Node *)program, &bv);
    }
    iron_method_index_free(ctx.methods);
    iron_object_index_free(ctx.objects);
    shfree(ctx.type_name_counts);
}
