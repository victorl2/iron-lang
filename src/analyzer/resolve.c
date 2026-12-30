/* resolve.c — Two-pass name resolution for Iron.
 *
 * Pass 1a: Collect top-level declarations into the global scope.
 * Pass 1b: Attach method declarations to their owning types.
 * Pass 2:  Walk the full AST resolving all Iron_Ident nodes.
 *
 * Uses direct switch dispatch (not iron_ast_walk visitor) so we have
 * full control over scope push/pop ordering.
 */

#include "analyzer/stdlib_private.h"
#include "analyzer/intrinsics.h"
#include "hir/stdlib_origin.h"
#include "comptime/comptime.h"
#include "analyzer/generics.h"
#include "analyzer/method_index.h"
#include "analyzer/resolve.h"
#include "analyzer/typo_candidate.h"
#include "lexer/lexer.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* ── Resolver context ────────────────────────────────────────────────────── */

typedef struct {
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    Iron_Scope    *global_scope;
    Iron_Scope    *current_scope;
    /* Set when inside a method body. NULL if in a regular function. */
    Iron_MethodDecl *current_method;
    /* The object type_name for the current method. NULL outside methods. */
    const char      *current_type_name;
    /* HARD-05: cooperative cancellation flag (NULL means never cancel). */
    const _Atomic bool *cancel_flag;
    /* HARD-09 CR-03: counter of push_scope calls that failed (arena OOM)
     * and silently aliased to the current scope. pop_scope must skip the
     * same number of pops so the scope stack stays balanced. */
    int skipped_scope_pushes;
    /* Top-level `val _ = e` declarations named so far (discard_global_name). */
    int discard_globals;
    /* HARD-09 CR-03: set true when an OOM path was taken so diagnostics
     * can be suppressed cascades-style without aborting. Mirrors the
     * parser's p->in_error_recovery flag. */
    bool in_error_recovery;

    /* Rate-limit the audit-hint note attached to E0320. The note
     * ("audit your public surface with: grep -n '^pub '") is useful once
     * per build but spammy on subsequent occurrences. */
    bool emitted_first_e0320;

    /* Stdlib carve-out: line number where the user's source begins. Decls
     * whose span.line is below this value are stdlib (prepended via
     * build.c / check.c pipelines) and are treated as implicitly pub. Set
     * to 0 when no stdlib was prepended (no carve-out active). Threaded
     * from Iron_Parser.user_source_start_line via Iron_Program at the
     * resolver entry point. */
    int user_source_start_line;

    /* Phase 17 VAL-01: set true while resolving the LHS of an assignment
     * statement whose target is a bare IDENT (e.g. `x = 30`). When the
     * resolver finds the IDENT undefined under this flag, it emits
     * IRON_ERR_MISSING_VAL_VAR ("must specify val or var") rather than
     * the generic IRON_ERR_UNDEFINED_VAR — bare-assignment-with-no-binding
     * is the canonical "you forgot val/var" syntax shape per spec §5.1.
     *
     * The flag is set ONLY when as->target->kind == IRON_NODE_IDENT, so
     * `obj.field = ...` and `arr[i] = ...` continue to surface as
     * IRON_ERR_UNDEFINED_VAR / field-access errors. The flag is cleared
     * before walking as->value so a use of `y` in `x = y` (where neither
     * is bound) still gets E0200 on `y`. */
    bool is_assign_lhs;
    Iron_Program *program;   /* for user-generic template classification */
    /* The program's objects by name (resolve_is_template), so finding the
     * object of each method is not a scan of every declaration. */
    Iron_ObjectIndex *objects;
    Iron_MethodIndex *methods; /* distinguish field-wise construction from a declared init */
    /* True while resolving a bare-identifier match arm pattern, the one
     * place an unqualified enum variant name is allowed. */
    bool in_match_pattern;
    /* The file and span of the function or method whose body is being
     * resolved (see TypeCtx.body_file in typecheck.c). */
    const char *body_file;
    Iron_Span   body_span;
    const Iron_Node *body_decl;
} ResolveCtx;

static const char *const *instance_arguments(const Iron_Node *decl, int *count);
static bool names_type_argument(ResolveCtx *ctx, const char *name);

/* ── Forward declarations ────────────────────────────────────────────────── */

static void resolve_node(ResolveCtx *ctx, Iron_Node *node);

/* Whether decl is a user generic template, which is resolved through its
 * instances. */
static bool resolve_is_template(ResolveCtx *ctx, Iron_Node *decl) {
    if (!ctx->program) return false;
    if (!ctx->objects)
        ctx->objects = iron_object_index_new(ctx->program->decls, ctx->program->decl_count);
    else
        iron_object_index_sync(ctx->objects, ctx->program->decls, ctx->program->decl_count);
    return iron_generics_is_template(ctx->objects, decl);
}
static void resolve_expr(ResolveCtx *ctx, Iron_Node *node);

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static void push_scope(ResolveCtx *ctx, Iron_ScopeKind kind) {
    /* HARD-09 CR-03: iron_scope_create may return NULL on arena OOM. Fall
     * back to the current scope (alias it as the "new" scope) and record
     * the skipped push so the matching pop_scope does not unbalance the
     * stack. The degraded path causes duplicate-decl diagnostics where a
     * nested scope would have shadowed, but avoids aborting compilation. */
    Iron_Scope *ns = iron_scope_create(ctx->arena, ctx->current_scope, kind);
    if (ns) {
        ctx->current_scope = ns;
    } else {
        ctx->skipped_scope_pushes++;
        ctx->in_error_recovery = true;
    }
}

static void pop_scope(ResolveCtx *ctx) {
    /* HARD-09 CR-03: consume skipped-push counter first so the matching
     * pops for failed pushes are no-ops. */
    if (ctx->skipped_scope_pushes > 0) {
        ctx->skipped_scope_pushes--;
        return;
    }
    if (ctx->current_scope && ctx->current_scope->parent) {
        ctx->current_scope = ctx->current_scope->parent;
    }
}

static void define_sym(ResolveCtx *ctx, const char *name, Iron_SymbolKind kind,
                        Iron_Node *decl_node, Iron_Span span, bool is_mutable,
                        bool is_private) {
    /* `val _ = e` evaluates e and discards it (manual 4.2): `_` names
     * nothing, so a scope may hold any number of them. */
    if (kind == IRON_SYM_VARIABLE && name && strcmp(name, "_") == 0) return;
    Iron_Symbol *sym = iron_symbol_create(ctx->arena, name, kind, decl_node, span);
    /* HARD-09 CR-03: iron_symbol_create may return NULL on arena OOM.
     * Skip insertion; subsequent lookups emit "undefined identifier" which
     * is a safe, non-crashing degraded mode. */
    if (!sym) { ctx->in_error_recovery = true; return; }
    sym->is_mutable  = is_mutable;
    sym->is_private  = is_private;
    if (!iron_scope_define(ctx->current_scope, ctx->arena, sym)) {
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_DUPLICATE_DECL, span,
                       "duplicate declaration", NULL);
    }
}

/* A top-level `val _ = e` runs e when the program starts and keeps what it
 * gave until the program ends, like any global, but under a name of its
 * own: `_` names nothing, so a file may hold several, and each is a
 * separate global of the generated program. */
static const char *discard_global_name(ResolveCtx *ctx, const char *name) {
    if (!name || strcmp(name, "_") != 0) return name;
    char buf[40];
    snprintf(buf, sizeof(buf), "__discard_%d", ++ctx->discard_globals);
    const char *copy = iron_arena_strdup(ctx->arena, buf, strlen(buf));
    return copy ? copy : name;
}

/* A top-level binding Pass 1a defined already (this very declaration). */
static bool global_predefined(ResolveCtx *ctx, const char *name, Iron_Node *decl) {
    if (!name || ctx->current_scope != ctx->global_scope) return false;
    Iron_Symbol *sym = iron_scope_lookup_local(ctx->global_scope, name);
    /* Pass 1a also rejected globals with built-in names. Do not put
     * them back into scope after resolving their initializer. */
    return (sym && sym->decl_node == decl) || iron_builtin_type_without_symbol(name);
}

/* Emit an "undefined variable" diagnostic for an unresolved identifier.
 * Phase 4 Plan 04-01 (EDIT-07): enrich with .suggestion = best Levenshtein
 * candidate from the visible scope chain (max distance 2).
 *
 * Phase 17 VAL-01: when the IDENT is the LHS of a bare assignment
 * (ctx->is_assign_lhs set), reroute to IRON_ERR_MISSING_VAL_VAR with the
 * spec-mandated message + hint. The bare-`x = 30` shape with no `val`/`var`
 * declarator is the spec's canonical "you forgot the modifier" syntax;
 * surfacing it as "must specify val or var" gives the user a single
 * actionable diagnostic with the same code as the field-decl site
 * (parser.c:3702-3708) so Phase 34 LSP-06 quickfix can route both through
 * one entry. Reassignment to existing `var` bindings (e.g.
 * `var y = 20; y = 30`) is unaffected — the IDENT resolves successfully,
 * neither E0200 nor E176 fires. */
static void emit_undefined(ResolveCtx *ctx, const char *name, Iron_Span span) {
    if (ctx->is_assign_lhs) {
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_MISSING_VAL_VAR, span,
                       "must specify val or var",
                       "insert 'val' for an immutable binding "
                       "(or 'var' to allow reassignment)");
        return;
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "undefined identifier '%s'", name);
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (resolve.c:emit_undefined msg) */ msg_copy = "analyzer error"; }
    const char *suggestion = iron_did_you_mean(ctx->arena,
        iron_best_typo_candidate(ctx->current_scope, ctx->arena, name));
    if (!suggestion) {
        char help[320];
        snprintf(help, sizeof(help),
                 "declare '%s' before using it, or import the module that defines it",
                 name);
        suggestion = iron_arena_strdup(ctx->arena, help, strlen(help));
    }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                   IRON_ERR_UNDEFINED_VAR, span, msg_copy, suggestion);
}

/* Phase 93 VIS-03: classify a symbol as stdlib via the line-offset carve-out.
 * Stdlib decls are prepended to the user source by build.c / check.c; their
 * AST span.line is below ctx->user_source_start_line. Returns true when the
 * symbol's declaring line is in the stdlib prefix. When the carve-out is
 * inactive (user_source_start_line <= 0) every decl tests false so the gate
 * still works on synthetic cross-module test inputs (e.g. unit tests). */
static bool is_stdlib_decl(ResolveCtx *ctx, Iron_Symbol *sym) {
    /* With `-- @file: ... @line:` markers every file's lines restart at 1,
     * so a line threshold would call a user declaration near the top of a
     * file stdlib. Decide by the declaring file whenever the driver
     * registered its stdlib files. */
    int origin = iron_stdlib_origin_classify(sym->span.filename);
    if (origin >= 0) return origin == 1;
    if (ctx->user_source_start_line <= 0) return false;
    return sym->span.line > 0 &&
           sym->span.line < (uint32_t)ctx->user_source_start_line;
}

/* The file a name is written in. The body of a reflection loop is cloned
 * once per field and each clone carries the span of the field, which may
 * be declared in another file: there the code is the enclosing function's
 * (#1539). */
static const char *use_site_file(const ResolveCtx *ctx, const Iron_Ident *id) {
    return id->in_reflection_body && ctx->body_file ? ctx->body_file
                                                    : id->span.filename;
}

/* Phase 93 VIS-03: emit E0320 for a cross-module reference to a non-pub
 * symbol. Includes the declaring file, the use-site file, and (on the first
 * emission per build only) a help+note pair recommending `grep -n '^pub '`
 * to audit the public surface. The note is rate-limited so multi-error
 * compiles stay readable. */
static void emit_cross_module_private(ResolveCtx *ctx,
                                      Iron_Symbol *sym,
                                      Iron_Ident  *id) {
    const char *use_file = use_site_file(ctx, id);
    /* A name in the expansion of a reflection loop carries the span of the
     * reflected field: report it at the function that holds the loop. */
    Iron_Span at = id->span;
    bool expanded = id->in_reflection_body && ctx->body_file && id->span.filename &&
                    strcmp(ctx->body_file, id->span.filename) != 0;
    if (expanded) at = ctx->body_span;
    char msg[512];
    snprintf(msg, sizeof(msg),
             "private symbol '%s' (declared in %s) is not visible from %s%s",
             id->name,
             sym->span.filename ? sym->span.filename : "<unknown>",
             use_file ? use_file : "<unknown>",
             expanded ? ": a reflection loop of this function uses it" : "");
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) iron_oom_abort("resolve.c:emit_cross_module_private msg");

    const char *hint;
    if (iron_origin_is_library_stub(sym->span.filename)) {
        hint = "use the library's public declarations instead";
    } else if (!ctx->emitted_first_e0320) {
        hint = "add `pub` to the declaration to expose it across module boundaries\n"
               "note: audit your public surface with: grep -n '^pub ' src/*.iron";
    } else {
        hint = "add `pub` to the declaration to expose it across module boundaries";
    }

    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                   IRON_ERR_CROSS_MODULE_PRIVATE, at, msg_copy, hint);
    ctx->emitted_first_e0320 = true;
}

/* ── Pass 1a: Collect top-level declarations ─────────────────────────────── */

/* Primitive types already occupy the global scope for conversions
 * such as Int(x). These names have no symbol: Simd[T, N], for example,
 * is recognized precisely when lookup finds no declaration (#1729). */
bool iron_builtin_type_without_symbol(const char *name) {
    if (!name || name[0] < 'A' || name[0] > 'Z') return false;
    return strcmp(name, "Void") == 0 || strcmp(name, "Simd") == 0 ||
           strcmp(name, "Mask") == 0 || strcmp(name, "Task") == 0 ||
           strcmp(name, "View") == 0 || strcmp(name, "ViewMut") == 0 ||
           strcmp(name, "Bytes") == 0 || strcmp(name, "Self") == 0;
}

static bool conflicts_with_builtin(ResolveCtx *ctx, const char *name, Iron_Span span) {
    if (!iron_builtin_type_without_symbol(name)) return false;
    char msg[128];
    snprintf(msg, sizeof(msg), "'%s' is a built-in type name", name);
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                   IRON_ERR_DUPLICATE_DECL, span,
                   iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                   "choose another name for this top-level declaration");
    return true;
}

/* Type names the core runtime header (always included in generated C)
 * already defines as Iron_<Name>. A user type with one of these names
 * emitted a second `struct Iron_<Name>` and failed in clang. */
static const char *const k_runtime_type_names[] = {
    "Channel", "Closure", "CondVar", "Deadline", "Error", "FatPtr", "Handle",
    "Lock", "Mutex", "Pool", "PoolWait", "RcHeader", "String", NULL
};

static void check_runtime_type_name(ResolveCtx *ctx, const char *name,
                                    Iron_Span span) {
    if (!name) return;
    /* Only user declarations: the stdlib wrappers declare some of these
     * (Channel, Mutex) as the Iron face of the runtime type. */
    if (iron_stdlib_origin_classify(span.filename) != 0) return;
    for (int i = 0; k_runtime_type_names[i]; i++) {
        if (strcmp(name, k_runtime_type_names[i]) != 0) continue;
        char msg[256];
        snprintf(msg, sizeof(msg), "type name '%s' is reserved by the runtime", name);
        const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_DUPLICATE_DECL, span,
                       msg_copy ? msg_copy : "type name is reserved by the runtime",
                       "choose another name for this type");
        return;
    }
}

static void duplicate_object(const Iron_ObjectDecl *od, bool library, const char *file,
                             Iron_Arena *arena, Iron_DiagList *diags) {
    const char *name = od->name ? od->name : "?";
    char msg[256], help[256];
    snprintf(msg, sizeof(msg), "duplicate type declaration '%s'", name);
    if (library && iron_origin_is_library_stub(file))
        snprintf(help, sizeof(help), "`%s` already declares '%s'; rename this one", file, name);
    else if (library)
        snprintf(help, sizeof(help), "the standard library already declares '%s'; rename this one", name);
    else
        snprintf(help, sizeof(help), "rename one of the two declarations");
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_DUPLICATE_DECL, od->span, msg, help);
}

struct Iron_RejectedObject {
    const char *key;
    const char *value; /* file that owns the name */
};

static void free_rejected_objects(void *ptr) {
    struct Iron_RejectedObject *objects = ptr;
    shfree(objects);
}

bool iron_object_rejected(const Iron_Program *program, const char *name) {
    if (!program || !program->rejected_objects || !name) return false;
    struct Iron_RejectedObject *objects = program->rejected_objects;
    return shgeti(objects, name) >= 0;
}

/* Object members are separate top-level declarations. Once the library
 * has the name, attaching a second object's members by name checks its
 * init against the library's fields and changes calls inside the library.
 * Do this once, before patches, interface defaults and generic rounds. */
void iron_reject_library_redeclarations(Iron_Program *program, Iron_Arena *arena,
                                        Iron_DiagList *diags) {
    struct { const char *key; Iron_ObjectDecl *value; } *library = NULL;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (!od->name || od->is_patch) continue;
        Iron_ObjectDecl *first = shget(library, od->name);
        if (!first) {
            if (iron_stdlib_origin_classify(od->span.filename) == 1)
                shput(library, od->name, od);
            continue;
        }
        duplicate_object(od, true, first->span.filename, arena, diags);
        shput(program->rejected_objects, od->name, first->span.filename);
    }
    if (program->rejected_objects) {
        if (!iron_arena_on_free(arena, free_rejected_objects, program->rejected_objects))
            iron_oom_abort("duplicate object names");
        int kept = 0;
        for (int i = 0; i < program->decl_count; i++) {
            Iron_Node *d = program->decls[i];
            const char *name = NULL;
            if (d && d->kind == IRON_NODE_OBJECT_DECL) name = ((Iron_ObjectDecl *)d)->name;
            if (d && d->kind == IRON_NODE_METHOD_DECL) name = ((Iron_MethodDecl *)d)->type_name;
            const char *owner = name ? shget(program->rejected_objects, name) : NULL;
            if (owner) {
                /* Keep the original and its patches, including standard
                 * library patches declared in another prelude file. */
                const char *file = d->span.filename;
                if (iron_stdlib_origin_classify(file) != 1 ||
                    (iron_origin_is_library_stub(file) && strcmp(file, owner))) continue;
            }
            program->decls[kept++] = d;
        }
        /* Generic instances are appended to this same array. */
        arrsetlen(program->decls, kept);
        program->decl_count = kept;
    }
    shfree(library);
}

static void collect_decl(ResolveCtx *ctx, Iron_Node *node) {
    switch ((int)(node->kind)) {
        case IRON_NODE_OBJECT_DECL: {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)node;
            /* Phase 86 PATCH-02: patches are NOT type declarations. An
             * is_patch=true ObjectDecl contributes methods/inits to an
             * existing type; treating it as a new type would collide on
             * the real target's name and shadow the original. The patch
             * registry (iron_type_patch_registry_build) keys on
             * target_type_name, so no global symbol is needed here. */
            if (od->is_patch) break;
            if (conflicts_with_builtin(ctx, od->name, od->span)) break;
            check_runtime_type_name(ctx, od->name, od->span);
            /* A field named twice (the C struct had a duplicate member). */
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *fi = (Iron_Field *)od->fields[i];
                if (!fi || !fi->name) continue;
                for (int j = 0; j < i; j++) {
                    Iron_Field *fj = (Iron_Field *)od->fields[j];
                    if (!fj || !fj->name || strcmp(fi->name, fj->name) != 0) continue;
                    char msg[256];
                    snprintf(msg, sizeof(msg), "object '%s' declares field '%s' twice",
                             od->name ? od->name : "?", fi->name);
                    const char *mc = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_DUPLICATE_DECL, fi->span,
                                   mc ? mc : "duplicate field", NULL);
                    break;
                }
            }
            /* Create an object type and attach to symbol */
            Iron_Type *ty = iron_type_make_object(ctx->arena, od);
            Iron_Symbol *sym = iron_symbol_create(ctx->arena, od->name,
                                                   IRON_SYM_TYPE,
                                                   node, od->span);
            /* HARD-09 CR-03: skip this decl on arena OOM. */
            if (!sym) { ctx->in_error_recovery = true; break; }
            sym->type = ty;
            /* Phase 93 VIS-02/03: propagate the AST is_pub bit. */
            sym->is_pub = od->is_pub;
            /* An enum declared earlier with a variant of this name
             * (`enum Tok { Pair(Int, Int) }` and `object Pair`): the variant
             * is still reached as Tok.Pair (manual 4.7: the qualifier may
             * be omitted only when the name is unambiguous), so the type
             * takes the bare name instead of failing as a duplicate. */
            {
                Iron_Symbol *pv = iron_scope_lookup_local(ctx->global_scope, od->name);
                if (pv && pv->sym_kind == IRON_SYM_ENUM_VARIANT)
                    shput(ctx->global_scope->symbols, od->name, sym);
            }
            if (iron_scope_lookup_local(ctx->global_scope, od->name) != sym &&
                !iron_scope_define(ctx->global_scope, ctx->arena, sym)) {
                Iron_Symbol *prev = iron_scope_lookup(ctx->global_scope, sym->name);
                bool prev_in_stdlib = prev && is_stdlib_decl(ctx, prev);
                duplicate_object(od, prev_in_stdlib, prev ? prev->span.filename : NULL,
                                 ctx->arena, ctx->diags);
                if (prev && !prev_in_stdlib && prev->span.line > 0) {
                    char nmsg[256];
                    snprintf(nmsg, sizeof(nmsg), "'%s' is first declared here",
                             sym->name ? sym->name : "?");
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE,
                                   IRON_ERR_DUPLICATE_DECL, prev->span,
                                   iron_arena_strdup(ctx->arena, nmsg, strlen(nmsg)), NULL);
                }
            }
            break;
        }
        case IRON_NODE_INTERFACE_DECL: {
            Iron_InterfaceDecl *id = (Iron_InterfaceDecl *)node;
            if (conflicts_with_builtin(ctx, id->name, id->span)) break;
            check_runtime_type_name(ctx, id->name, id->span);
            /* A method declared twice (the C defined its dispatcher twice). */
            for (int i = 0; i < id->method_count; i++) {
                Iron_Node *mi = id->method_sigs[i];
                if (!mi || mi->kind != IRON_NODE_FUNC_DECL || !((Iron_FuncDecl *)mi)->name) continue;
                for (int j = 0; j < i; j++) {
                    Iron_Node *mj = id->method_sigs[j];
                    if (!mj || mj->kind != IRON_NODE_FUNC_DECL || !((Iron_FuncDecl *)mj)->name ||
                        strcmp(((Iron_FuncDecl *)mi)->name, ((Iron_FuncDecl *)mj)->name) != 0)
                        continue;
                    char msg[256];
                    snprintf(msg, sizeof(msg), "interface '%s' declares method '%s' twice",
                             id->name ? id->name : "?", ((Iron_FuncDecl *)mi)->name);
                    const char *mc = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_DUPLICATE_DECL, mi->span,
                                   mc ? mc : "duplicate interface method", NULL);
                    break;
                }
            }
            Iron_Type *ty = iron_type_make_interface(ctx->arena, id);
            Iron_Symbol *sym = iron_symbol_create(ctx->arena, id->name,
                                                   IRON_SYM_INTERFACE,
                                                   node, id->span);
            /* HARD-09 CR-03: skip this decl on arena OOM. */
            if (!sym) { ctx->in_error_recovery = true; break; }
            sym->type = ty;
            /* An interface is private to its file unless marked `pub`, as
             * every other top-level declaration (#842). */
            sym->is_pub = id->is_pub;
            if (!iron_scope_define_type(ctx->global_scope, ctx->arena, sym)) {
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_DUPLICATE_DECL, id->span,
                               "duplicate interface declaration", NULL);
            }
            break;
        }
        case IRON_NODE_ENUM_DECL: {
            Iron_EnumDecl *ed = (Iron_EnumDecl *)node;
            if (conflicts_with_builtin(ctx, ed->name, ed->span)) break;
            check_runtime_type_name(ctx, ed->name, ed->span);
            Iron_Type *ty = iron_type_make_enum(ctx->arena, ed);
            Iron_Symbol *enum_sym = iron_symbol_create(ctx->arena, ed->name,
                                                       IRON_SYM_ENUM,
                                                       node, ed->span);
            /* HARD-09 CR-03: skip this decl on arena OOM. */
            if (!enum_sym) { ctx->in_error_recovery = true; break; }
            enum_sym->type = ty;
            /* Phase 93 VIS-02/03: propagate is_pub onto the enum symbol. */
            enum_sym->is_pub = ed->is_pub;
            if (!iron_scope_define_type(ctx->global_scope, ctx->arena, enum_sym)) {
                /* An enum the standard library declares (Result, in the
                 * prelude since #1868): say so, a program that declared
                 * its own before then sees this once. */
                Iron_Symbol *first = ed->name ? iron_scope_lookup(ctx->global_scope, ed->name) : NULL;
                bool library = first && first->span.filename &&
                               iron_stdlib_origin_classify(first->span.filename) == 1 &&
                               iron_stdlib_origin_classify(ed->span.filename) != 1;
                char msg[256];
                snprintf(msg, sizeof(msg),
                         library ? "'%s' is declared by the standard library"
                                 : "duplicate enum declaration", ed->name ? ed->name : "?");
                const char *mc = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_DUPLICATE_DECL, ed->span,
                               mc ? mc : "duplicate enum declaration",
                               library ? "remove this declaration and use the library's, "
                                         "or choose another name" : NULL);
            }
            /* Register each variant as SYM_ENUM_VARIANT in global scope */
            for (int i = 0; i < ed->variant_count; i++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                Iron_Symbol *vsym = iron_symbol_create(ctx->arena, ev->name,
                                                        IRON_SYM_ENUM_VARIANT,
                                                        ed->variants[i], ev->span);
                /* HARD-09 CR-03: skip this variant on arena OOM. */
                if (!vsym) { ctx->in_error_recovery = true; continue; }
                vsym->type = ty;
                /* Phase 93 VIS-02/03: variants inherit the enclosing enum's
                 * pub bit. This matches the locked decision in CONTEXT.md
                 * (no per-variant visibility). */
                vsym->is_pub = ed->is_pub;
                /* A variant named twice in one enum (the C defined its tag
                 * twice, #640). Variant names of different enums may repeat:
                 * the global define just keeps the first. */
                for (int j = 0; j < i; j++) {
                    Iron_EnumVariant *pv = (Iron_EnumVariant *)ed->variants[j];
                    if (pv && pv->name && ev->name && strcmp(pv->name, ev->name) == 0) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "enum '%s' declares variant '%s' twice",
                                 ed->name ? ed->name : "?", ev->name);
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_DUPLICATE_DECL, ev->span,
                                       iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                                       NULL);
                        break;
                    }
                }
                iron_scope_define(ctx->global_scope, ctx->arena, vsym);
            }
            /* Two variants of a payload-free enum with the same run-time
             * value (`Red = 1, Green = 1`, or `A = 1, B = 0, C`): they would
             * compare equal and `match` could not tell them apart; the C
             * had two `case` labels of one value and did not compile. An
             * enum with payloads is tagged by position, so its values
             * cannot collide. */
            if (!ed->has_payloads) {
                int64_t value = -1;
                int64_t *seen = NULL;
                for (int i = 0; i < ed->variant_count; i++) {
                    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                    if (!ev) { arrput(seen, INT64_MIN); continue; }
                    value = ev->has_explicit_value ? (int64_t)ev->explicit_value
                                                   : value + 1;
                    if (value > (int64_t)INT32_MAX) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "the value of enum variant '%s.%s' is out of range",
                                 ed->name ? ed->name : "?", ev->name ? ev->name : "?");
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_DUPLICATE_DECL, ev->span,
                                       iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                                       "a variant without a value takes the previous "
                                       "variant's value plus one; the largest value is "
                                       "2147483647");
                        break;
                    }
                    for (int j = 0; j < i; j++) {
                        if (seen[j] != value) continue;
                        Iron_EnumVariant *pv = (Iron_EnumVariant *)ed->variants[j];
                        char msg[320];
                        snprintf(msg, sizeof(msg),
                                 "enum variants '%s.%s' and '%s.%s' have the same value %lld",
                                 ed->name ? ed->name : "?", pv->name ? pv->name : "?",
                                 ed->name ? ed->name : "?", ev->name ? ev->name : "?",
                                 (long long)value);
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_DUPLICATE_DECL, ev->span,
                                       iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                                       ev->has_explicit_value
                                           ? "give each variant its own value"
                                           : "a variant without a value takes the previous "
                                             "variant's value plus one: give this one an "
                                             "explicit value, or reorder the variants");
                        break;
                    }
                    arrput(seen, value);
                }
                arrfree(seen);
            }
            break;
        }
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)node;
            if (conflicts_with_builtin(ctx, fd->name, fd->span)) break;
            Iron_Symbol *sym = iron_symbol_create(ctx->arena, fd->name,
                                                   IRON_SYM_FUNCTION,
                                                   node, fd->span);
            /* HARD-09 CR-03: skip this decl on arena OOM. */
            if (!sym) { ctx->in_error_recovery = true; break; }
            sym->is_private    = fd->is_private;
            /* Phase 93 VIS-02/03: propagate the AST is_pub bit. */
            sym->is_pub        = fd->is_pub;
            sym->is_extern     = fd->is_extern;
            sym->extern_c_name = fd->extern_c_name;
            if (!iron_scope_define(ctx->global_scope, ctx->arena, sym)) {
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_DUPLICATE_DECL, fd->span,
                               "duplicate function declaration", NULL);
            }
            break;
        }
        case IRON_NODE_IMPORT_DECL: {
            Iron_ImportDecl *imp = (Iron_ImportDecl *)node;
            /* Imports make a module's declarations available by their own
             * names; there are no module namespaces to alias. An alias used
             * to be accepted and then typed every `alias.f()` call as Void. */
            if (imp->alias) {
                char msg[256];
                snprintf(msg, sizeof(msg), "import aliases are not supported ('as %s')",
                         imp->alias);
                const char *mc = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_IMPORT_NOT_FOUND, imp->span,
                               mc ? mc : "import aliases are not supported",
                               "remove `as ...` and use the module's names directly, "
                               "e.g. Math.sqrt after `import math`");
            }
            break;
        }
        /* Global bindings are visible throughout the file, before their
         * declaration too (manual 5): define them here, not when Pass 2
         * reaches them. Pass 2 resolves the initializer and keeps this
         * symbol. A destructuring `val (a, b) = e` defines one global per
         * name. */
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            for (int i = 0; i < vd->binding_count; i++) {
                const char *bn = vd->binding_names[i];
                if (!bn) continue;  /* wildcard */
                if (conflicts_with_builtin(ctx, bn, vd->span)) continue;
                define_sym(ctx, bn, IRON_SYM_VARIABLE, node, vd->span,
                           /*is_mutable=*/false, /*is_private=*/false);
                if (vd->is_pub) {
                    Iron_Symbol *ds = iron_scope_lookup_local(ctx->global_scope, bn);
                    if (ds && ds->decl_node == node) ds->is_pub = true;
                }
            }
            if (vd->name && vd->binding_count == 0) {
                if (conflicts_with_builtin(ctx, vd->name, vd->span)) break;
                vd->name = discard_global_name(ctx, vd->name);
                define_sym(ctx, vd->name, IRON_SYM_VARIABLE, node, vd->span,
                           /*is_mutable=*/false, /*is_private=*/false);
                if (vd->is_pub) {
                    Iron_Symbol *ds = iron_scope_lookup_local(ctx->global_scope, vd->name);
                    if (ds && ds->decl_node == node) ds->is_pub = true;
                }
            }
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            if (vd->name) {
                if (conflicts_with_builtin(ctx, vd->name, vd->span)) break;
                vd->name = discard_global_name(ctx, vd->name);
                define_sym(ctx, vd->name, IRON_SYM_VARIABLE, node, vd->span,
                           /*is_mutable=*/true, /*is_private=*/false);
                if (vd->is_pub) {
                    Iron_Symbol *ds = iron_scope_lookup_local(ctx->global_scope, vd->name);
                    if (ds && ds->decl_node == node) ds->is_pub = true;
                }
            }
            break;
        }
        /* -Wswitch-enum opt-out: collect_decl only processes top-level
         * type/func/import declarations; method decls are handled in Pass 1b
         * and every other Iron_NodeKind (expressions, statements, literals)
         * is intentionally ignored at the top level. */
        default:
            /* Method decls handled in pass 1b; everything else ignored here */
            break;
    }
}

/* ── Pass 1b: Attach method declarations to their owning types ───────────── */

static void attach_method(ResolveCtx *ctx, Iron_Node *node) {
    if (node->kind != IRON_NODE_METHOD_DECL) return;

    Iron_MethodDecl *md = (Iron_MethodDecl *)node;

    /* Array extension methods (func [T].map(...)) have no owning type in scope */
    if (md->is_array_extension) return;

    /* The Ptr.of declaration describes a compiler builtin without an owner type. */
    if (md->type_name && !strcmp(md->type_name, "Ptr") && !strcmp(md->method_name, "of"))
        return;

    Iron_Symbol *owner = iron_scope_lookup(ctx->global_scope, md->type_name);
    if (!owner) {
        /* Phase 4 Plan 04-01 (EDIT-07): seed .suggestion with typo candidate. */
        const char *sug = iron_did_you_mean(ctx->arena,
            iron_best_typo_candidate(ctx->global_scope, ctx->arena, md->type_name));
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNDEFINED_VAR, md->span,
                       "method declared on undeclared type", sug);
        return;
    }
    if (owner->sym_kind != IRON_SYM_TYPE && owner->sym_kind != IRON_SYM_ENUM) {
        /* Phase 4 Plan 04-01 (EDIT-07): seed .suggestion with typo candidate. */
        const char *sug = iron_did_you_mean(ctx->arena,
            iron_best_typo_candidate(ctx->global_scope, ctx->arena, md->type_name));
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNDEFINED_VAR, md->span,
                       "method declared on non-object type", sug);
        return;
    }
    md->owner_sym = owner;
}

/* ── Resolve statements and expressions ──────────────────────────────────── */

static void resolve_node_list(ResolveCtx *ctx, Iron_Node **nodes, int count) {
    for (int i = 0; i < count; i++) {
        /* HARD-05: cancel poll inside bulk list walker. */
        if (iron_cancel_requested(ctx->cancel_flag)) return;
        if (nodes[i]) resolve_node(ctx, nodes[i]);
    }
}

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

/* Inline first-byte test before the helpers below: they run on the
 * receiver or callee of every call, and the build the check budgets
 * measure does not inline. */
#define SIMD_NAME_START(n) ((n) && ((n)[0] == 'S' || (n)[0] == 'M'))

/* A type written out as a receiver or callee, read by the type checker in
 * an earlier round (`Simd[UInt8, 16]`, typecheck.c simd_written_type): the
 * identifier is already bound, and no lookup can find its name. */
static inline bool is_written_out_type_ident(const Iron_Node *n) {
    if (n->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)n;
    return simd_base_name(id->name, '[') && id->resolved_sym &&
           id->resolved_sym->sym_kind == IRON_SYM_TYPE;
}

/* `Simd` and `Mask` as the base of a type written in expression position
 * (`Simd[UInt8, 64].load(v, 0)`), when no declaration or binding takes the
 * name. An enum variant does not: it is never indexed, and a type
 * annotation does not see it either (`enum Op { Mask, Shift }`). The type
 * checker handles the rest (typecheck.c, simd_written_type). */
static bool is_written_out_builtin_type(ResolveCtx *ctx, Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    const char *name = ((Iron_Ident *)n)->name;
    if (!SIMD_NAME_START(name) || !simd_base_name(name, '\0')) return false;
    Iron_Symbol *sym = iron_scope_lookup(ctx->current_scope, name);
    return !sym || sym->sym_kind == IRON_SYM_ENUM_VARIANT;
}

/* In f[Bytes] and f[View[Int]] the parser cannot yet distinguish a
 * type argument from an index. These types have no declaration. Bind the
 * name as a type on this occurrence only, so check_expr rejects it if
 * the brackets turn out to be indexing a value (#1641). Installing the
 * symbol in the scope would hide declarations of the same name. */
static void resolve_bracket_operand(ResolveCtx *ctx, Iron_Node *n) {
    if (!n || iron_cancel_requested(ctx->cancel_flag)) return;
    if (n->kind == IRON_NODE_IDENT) {
        Iron_Ident *id = (Iron_Ident *)n;
        const char *name = id->name;
        if ((name[0] == 'V' && (!strcmp(name, "View") || !strcmp(name, "ViewMut") ||
                                !strcmp(name, "Void"))) ||
            (name[0] == 'B' && !strcmp(name, "Bytes")) ||
            (name[0] == 'T' && !strcmp(name, "Task"))) {
            Iron_Symbol *sym = iron_scope_lookup(ctx->current_scope, name);
            if (!sym || sym->sym_kind == IRON_SYM_ENUM_VARIANT) {
                id->resolved_sym = iron_symbol_create(ctx->arena, name, IRON_SYM_TYPE,
                                                      NULL, id->span);
                if (!id->resolved_sym) ctx->in_error_recovery = true;
                return;
            }
        }
    } else if (n->kind == IRON_NODE_ARRAY_LIT) {
        /* A list or tuple type can contain another such name. */
        Iron_ArrayLit *a = (Iron_ArrayLit *)n;
        if (a->size) resolve_expr(ctx, a->size);
        for (int i = 0; i < a->element_count; i++)
            resolve_bracket_operand(ctx, a->elements[i]);
        return;
    }
    resolve_expr(ctx, n);
}

static void resolve_expr(ResolveCtx *ctx, Iron_Node *node) {
    if (!node) return;
    /* HARD-05: cancel poll at expression walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;
    resolve_node(ctx, node);
}

static void resolve_node(ResolveCtx *ctx, Iron_Node *node) {
    if (!node) return;
    /* HARD-05: cancel poll at the top of the recursive switch dispatcher. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;

    switch (node->kind) {
        /* ── Ident resolution ─────────────────────────────────────────────── */
        case IRON_NODE_IDENT: {
            Iron_Ident *id = (Iron_Ident *)node;

            /* Special: self */
            if (strcmp(id->name, "self") == 0) {
                if (!ctx->current_method) {
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_SELF_OUTSIDE_METHOD, id->span,
                                   "'self' used outside of method", NULL);
                    return;
                }
                /* Receiver-form methods:
                 *   - Phase 82 in-block methods (`object T { func m() { self.x } }`)
                 *     synthesize a receiver param literally named `self`, so the
                 *     symbol IS in scope and resolves cleanly.
                 *   - Phase 79 style (`func (t: T) m()`) binds the receiver under
                 *     its declared name (e.g. `t`); `self` is NOT in scope, so
                 *     emit the "use the receiver's declared name" diagnostic
                 *     rather than leaking `Iron_self_x` into clang.
                 * Probe the scope: if `self` resolves, use it; otherwise, for
                 * receiver-form methods, emit the Phase 79 diagnostic. */
                Iron_Symbol *sym = iron_scope_lookup(ctx->current_scope, "self");
                if (sym) {
                    id->resolved_sym = sym;
                    return;
                }
                if (ctx->current_method->is_static) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "'self' is not available in static function '%s'",
                             ctx->current_method->method_name
                                 ? ctx->current_method->method_name : "?");
                    char help[256];
                    snprintf(help, sizeof(help),
                             "a static function has no receiver: take a '%s' "
                             "parameter, or drop `static` to make it a method",
                             ctx->current_method->type_name
                                 ? ctx->current_method->type_name : "Self");
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_SELF_OUTSIDE_METHOD, id->span,
                                   iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                                   iron_arena_strdup(ctx->arena, help, strlen(help)));
                    return;
                }
                if (ctx->current_method->is_receiver_form) {
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_SELF_OUTSIDE_METHOD, id->span,
                                   "'self' is not defined in a receiver-form "
                                   "method — use the receiver's declared name",
                                   NULL);
                    return;
                }
                /* Non-receiver-form method where implicit `self` was defined
                 * earlier in this branch at the md->owner_sym site — falling
                 * through here means the sym wasn't in scope, which would be
                 * a bug; remain silent and let downstream catch it. */
                return;
            }

            /* Special: super */
            if (strcmp(id->name, "super") == 0) {
                if (!ctx->current_method) {
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_SELF_OUTSIDE_METHOD, id->span,
                                   "'super' used outside of method", NULL);
                    return;
                }
                /* Check if owning type has extends_name.
                 *
                 * PROT-04 rewrite (rank 10a, AUDIT-01): owner_sym can point
                 * to a non-object declaration (enum method, interface method)
                 * whose decl_node is Iron_EnumDecl or Iron_InterfaceDecl. The
                 * previous code cast unconditionally to Iron_ObjectDecl and
                 * silently misread extends_name at a foreign offset. Guard on
                 * decl_node->kind before the cast; emit a clean diagnostic
                 * for the non-object owner case. */
                if (ctx->current_method->owner_sym &&
                    ctx->current_method->owner_sym->decl_node) {
                    if (ctx->current_method->owner_sym->decl_node->kind !=
                        IRON_NODE_OBJECT_DECL) {
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_SUPER_NO_PARENT, id->span,
                                       "'super' is only valid inside methods of object types",
                                       NULL);
                        return;
                    }
                    IRON_NODE_ASSERT_KIND(ctx->current_method->owner_sym->decl_node,
                                          IRON_NODE_OBJECT_DECL);
                    Iron_ObjectDecl *od =
                        (Iron_ObjectDecl *)ctx->current_method->owner_sym->decl_node;
                    if (!od->extends_name) {
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_SUPER_NO_PARENT, id->span,
                                       "'super' used in type that does not extend another type",
                                       NULL);
                        return;
                    }
                } else {
                    /* owner_sym not set means method had unresolved type — already
                     * reported; silently skip here */
                    return;
                }
                /* Look up the parent type symbol.
                 *
                 * PROT-04 rewrite (rank 10b, AUDIT-01): the first guard above
                 * already returned for non-object owner, so this cast is
                 * structurally safe; still call IRON_NODE_ASSERT_KIND to
                 * document the invariant and catch any future guard drift. */
                IRON_NODE_ASSERT_KIND(ctx->current_method->owner_sym->decl_node,
                                      IRON_NODE_OBJECT_DECL);
                Iron_ObjectDecl *od =
                    (Iron_ObjectDecl *)ctx->current_method->owner_sym->decl_node;
                Iron_Symbol *parent_sym =
                    iron_scope_lookup(ctx->global_scope, od->extends_name);
                id->resolved_sym = parent_sym; /* may be NULL; caller checks */
                return;
            }

            /* Phase 87-02 SELF-01/02/03: "Self" is a contextual type keyword
             * that refers to the enclosing ObjectDecl type. Like lowercase
             * "self", it is not defined as a regular symbol in scope; the
             * typechecker handles its resolution. In method context, silently
             * skip the undefined-identifier check. Outside method context the
             * typechecker will emit E0259. */
            if (strcmp(id->name, "Self") == 0) {
                /* No resolver-level symbol; typechecker handles resolution. */
                break;
            }

            /* Normal identifier */
            Iron_Symbol *sym = iron_scope_lookup(ctx->current_scope, id->name);
            if (sym && sym->sym_kind == IRON_SYM_ENUM_VARIANT &&
                !ctx->in_match_pattern) {
                /* Enum variants live in their enum's namespace; a bare
                 * variant name in an expression has no C counterpart. */
                const char *enum_name = (sym->type && sym->type->kind == IRON_TYPE_ENUM &&
                                         sym->type->enu.decl)
                    ? sym->type->enu.decl->name : NULL;
                char msg[256];
                snprintf(msg, sizeof(msg), "undefined identifier '%s'", id->name);
                char help[256];
                snprintf(help, sizeof(help),
                         "enum variants are qualified by their enum: write '%s.%s'",
                         enum_name ? enum_name : "Enum", id->name);
                const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                const char *help_copy = iron_arena_strdup(ctx->arena, help, strlen(help));
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNDEFINED_VAR, id->span,
                               msg_copy ? msg_copy : "undefined identifier",
                               help_copy);
                break;
            }
            if (sym) {
                id->resolved_sym = sym;

                /* Phase 93 VIS-03: cross-module visibility check.
                 *
                 * Fires only on global-scope top-level symbols (FUNCTION /
                 * TYPE / ENUM / INTERFACE / global bindings). A variant
                 * identifier gets here only as a bare match arm, and its
                 * lookup by name may find another enum's variant: the type
                 * checker judges it against the subject's enum (#1705).
                 * Locals, params, fields, self,
                 * super, Self are never subject to this check (they are
                 * either earlier in this case body or have a different
                 * Iron_SymbolKind). An interface named in an expression
                 * (`Parse.from(...)`, a static call) is checked here; one
                 * named in a type annotation or an `impl` list is checked
                 * by the type checker (#842). Stdlib carve-out (line-offset
                 * based) makes stdlib decls implicitly pub; a library stub
                 * is not exempt: what it declares without `pub` is a
                 * private type of the library that its public declarations
                 * name (#1430). An identifier the compiler wrote for `Self` in
                 * an interface default (stands_for_self) is skipped like
                 * `Self` itself: it is not a use by the interface's file
                 * (#1594). */
                bool global_binding = sym->sym_kind == IRON_SYM_VARIABLE && sym->decl_node &&
                    ((sym->decl_node->kind == IRON_NODE_VAL_DECL &&
                      ((Iron_ValDecl *)sym->decl_node)->is_global) ||
                     (sym->decl_node->kind == IRON_NODE_VAR_DECL &&
                      ((Iron_VarDecl *)sym->decl_node)->is_global));
                bool is_global =
                    sym->sym_kind == IRON_SYM_FUNCTION ||
                    sym->sym_kind == IRON_SYM_TYPE     ||
                    sym->sym_kind == IRON_SYM_ENUM     ||
                    sym->sym_kind == IRON_SYM_INTERFACE ||
                    global_binding;
                if (is_global && !sym->is_pub && !id->stands_for_self &&
                    sym->span.filename && id->span.filename &&
                    (!is_stdlib_decl(ctx, sym) || iron_origin_is_library_stub(sym->span.filename))) {
                    const char *use_file = use_site_file(ctx, id);
                    bool same_file =
                        sym->span.filename == use_file ||
                        strcmp(sym->span.filename, use_file) == 0;
                    if (!same_file && !names_type_argument(ctx, sym->name)) {
                        emit_cross_module_private(ctx, sym, id);
                    }
                }
                /* The library's own helpers, tables and externs
                 * (stdlib_private.h). */
                if ((sym->sym_kind == IRON_SYM_FUNCTION || global_binding) &&
                    !id->result_method &&
                    iron_stdlib_private_decl(sym->name) &&
                    iron_stdlib_private_in_library(sym->span, ctx->user_source_start_line) &&
                    !iron_stdlib_private_in_library(ctx->body_file ? ctx->body_span : id->span,
                                                    ctx->user_source_start_line)) {
                    /* Inside the expansion of a reflection loop the name
                     * carries the span of the reflected field. */
                    Iron_Span at = id->span;
                    bool expanded = ctx->body_file &&
                        iron_stdlib_private_in_library(at, ctx->user_source_start_line);
                    if (expanded) at = ctx->body_span;
                    char msg[256];
                    snprintf(msg, sizeof(msg), "'%s' is private to the standard library%s",
                             id->name,
                             expanded ? ": a reflection loop of this function uses it" : "");
                    const char *mc = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    if (!mc) iron_oom_abort("resolve.c:stdlib private msg");
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_CROSS_MODULE_PRIVATE, at, mc,
                                   "it is an internal of the library, not part of a module's "
                                   "documented functions");
                }
            } else {
                emit_undefined(ctx, id->name, id->span);
            }
            break;
        }

        /* ── Declarations ─────────────────────────────────────────────────── */

        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)node;

            /* Extern funcs have no body — skip resolution entirely */
            if (fd->is_extern) break;
            /* A user generic template is resolved through its instances. */
            if (resolve_is_template(ctx, node)) break;

            push_scope(ctx, IRON_SCOPE_FUNCTION);
            if (ctx->current_scope) ctx->current_scope->owner_name = fd->name;

            /* Define params */
            for (int i = 0; i < fd->param_count; i++) {
                Iron_Param *p = (Iron_Param *)fd->params[i];
                Iron_Symbol *ps = iron_symbol_create(ctx->arena, p->name,
                                                      IRON_SYM_PARAM,
                                                      fd->params[i], p->span);
                /* HARD-09 CR-03: skip this param on arena OOM. */
                if (!ps) { ctx->in_error_recovery = true; continue; }
                ps->is_mutable = p->is_var;
                iron_scope_define(ctx->current_scope, ctx->arena, ps);
            }

            /* Resolve body */
            if (fd->body) resolve_node(ctx, fd->body);

            pop_scope(ctx);
            break;
        }

        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *md = (Iron_MethodDecl *)node;
            if (resolve_is_template(ctx, node)) break;

            /* Save previous method context */
            Iron_MethodDecl *prev_method = ctx->current_method;
            const char      *prev_type   = ctx->current_type_name;

            ctx->current_method    = md;
            ctx->current_type_name = md->type_name;

            push_scope(ctx, IRON_SCOPE_FUNCTION);
            if (ctx->current_scope) ctx->current_scope->owner_name = md->method_name;

            /* Phase 80 MUT-09: reject `mut` on non-struct receiver types.
             * Primitive types (Int, Float, Bool, String, etc.) ARE registered
             * in global scope as IRON_SYM_TYPE symbols (resolve.c:1037-1063),
             * but with decl_node=NULL (no user-declared AST node). User-declared
             * struct/object/enum types carry a non-NULL decl_node pointing at
             * the OBJECT_DECL or ENUM_DECL AST node. We use that distinction
             * to identify "struct-like" receiver owners:
             *   - user object/struct  -> sym_kind=IRON_SYM_TYPE, decl_node!=NULL
             *   - user enum           -> sym_kind=IRON_SYM_ENUM, decl_node!=NULL
             *   - primitive alias     -> sym_kind=IRON_SYM_TYPE, decl_node==NULL
             *   - undeclared type     -> owner_sym==NULL (attach_method emits E0200)
             * Any non-struct-like mut-receiver declaration gets the MUT-specific
             * diagnostic so the user sees actionable guidance instead of (or
             * in addition to) the generic "method declared on undeclared type".
             *
             * Fires once per offending declaration. Gated on is_receiver_form
             * + params[0]->is_mut_receiver so it never hits classic
             * `func T.m()` form or non-mut receiver-form methods. */
            if (iron_method_recv_count(md) == 1 && md->param_count > 0) {
                Iron_Param *recv = (Iron_Param *)md->params[0];
                if (recv && recv->is_mut_receiver) {
                    bool owner_is_struct_like =
                        (md->owner_sym &&
                         md->owner_sym->decl_node &&
                         (md->owner_sym->sym_kind == IRON_SYM_TYPE ||
                          md->owner_sym->sym_kind == IRON_SYM_ENUM));
                    if (!owner_is_struct_like) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "'mut' on non-struct receiver type '%s' — "
                                 "only struct/composite types support mut",
                                 md->type_name ? md->type_name : "?");
                        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_MUT_ON_PRIMITIVE, md->span,
                                       msg, NULL);
                    }
                }
            }

            /* Define implicit 'self' — classic form only. Receiver form
             * uses the declared receiver name (e.g. `t` in `func (t: Timer) ...`)
             * and has no implicit `self`; references to `self` in the body
             * should fall through to the normal undefined-identifier path. */
            if (md->owner_sym && !md->is_receiver_form) {
                Iron_Symbol *self_sym = iron_symbol_create(ctx->arena, "self",
                                                            IRON_SYM_VARIABLE,
                                                            node, md->span);
                /* HARD-09 CR-03: skip self binding on arena OOM. */
                if (self_sym) {
                    self_sym->is_mutable = true;
                    self_sym->type = md->owner_sym->type;
                    iron_scope_define(ctx->current_scope, ctx->arena, self_sym);
                } else {
                    ctx->in_error_recovery = true;
                }
            }

            /* Define params */
            for (int i = 0; i < md->param_count; i++) {
                Iron_Param *p = (Iron_Param *)md->params[i];
                Iron_Symbol *ps = iron_symbol_create(ctx->arena, p->name,
                                                      IRON_SYM_PARAM,
                                                      md->params[i], p->span);
                /* HARD-09 CR-03: skip this param on arena OOM. */
                if (!ps) { ctx->in_error_recovery = true; continue; }
                /* Phase 80 MUT-02: receiver-form methods use is_mut_receiver
                 * for the receiver binding (params[0] when md->is_receiver_form).
                 * Regular params — including the non-receiver params of a
                 * receiver-form method — continue to use the existing is_var
                 * rule. Phase 79's parser guarantees is_mut_receiver is false
                 * on non-receiver params. */
                if (iron_method_recv_count(md) == 1 && i == 0) {
                    ps->is_mutable = p->is_mut_receiver;
                } else {
                    ps->is_mutable = p->is_var;
                }
                iron_scope_define(ctx->current_scope, ctx->arena, ps);
            }

            /* Resolve body */
            if (md->body) resolve_node(ctx, md->body);

            pop_scope(ctx);

            ctx->current_method    = prev_method;
            ctx->current_type_name = prev_type;
            break;
        }

        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            /* Resolve init first, then define (prevents self-referencing) */
            if (vd->init) resolve_expr(ctx, vd->init);
            /* Phase 59 01d: destructure binding defines multiple symbols. */
            if (vd->binding_count > 0) {
                for (int i = 0; i < vd->binding_count; i++) {
                    if (vd->binding_names[i] &&  /* skip wildcards */
                        !global_predefined(ctx, vd->binding_names[i], node)) {
                        define_sym(ctx, vd->binding_names[i], IRON_SYM_VARIABLE,
                                   node, vd->span,
                                   /*is_mutable=*/false, /*is_private=*/false);
                    }
                }
            } else if (vd->name && !global_predefined(ctx, vd->name, node)) {
                define_sym(ctx, vd->name, IRON_SYM_VARIABLE, node, vd->span,
                           /*is_mutable=*/false, /*is_private=*/false);
                if (vd->is_pub) {
                    Iron_Symbol *ds = iron_scope_lookup_local(ctx->current_scope, vd->name);
                    if (ds) ds->is_pub = true;
                }
            }
            break;
        }

        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            if (vd->init) resolve_expr(ctx, vd->init);
            if (!global_predefined(ctx, vd->name, node))
                define_sym(ctx, vd->name, IRON_SYM_VARIABLE, node, vd->span,
                           /* `val x = match ...`: a val once its match has run. */
                           /*is_mutable=*/!(vd->match_result && vd->match_val),
                           /*is_private=*/false);
            if (vd->is_pub) {
                Iron_Symbol *ds = iron_scope_lookup_local(ctx->current_scope, vd->name);
                if (ds) ds->is_pub = true;
            }
            break;
        }

        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)node;
            push_scope(ctx, IRON_SCOPE_BLOCK);
            for (int i = 0; i < b->stmt_count; i++) {
                if (b->stmts[i]) resolve_node(ctx, b->stmts[i]);
            }
            pop_scope(ctx);
            break;
        }

        /* ── Statements ───────────────────────────────────────────────────── */

        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            /* Phase 17 VAL-01: tag the LHS walk so emit_undefined reroutes
             * a bare-IDENT-undefined into IRON_ERR_MISSING_VAL_VAR. We tag
             * ONLY when target is a bare IDENT — `obj.field = …`,
             * `arr[i] = …`, etc. fall through with the flag clear so the
             * receiver/index expressions still surface as E0200 when their
             * own subexpressions are undefined. Save/restore in case of
             * nested assigns inside RHS. */
            bool prev_lhs = ctx->is_assign_lhs;
            ctx->is_assign_lhs = (as->target && as->target->kind == IRON_NODE_IDENT);
            resolve_expr(ctx, as->target);
            ctx->is_assign_lhs = prev_lhs;
            resolve_expr(ctx, as->value);
            break;
        }

        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
            if (rs->value) resolve_expr(ctx, rs->value);
            break;
        }

        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            if (is->is_comptime) break;
            resolve_expr(ctx, is->condition);
            if (is->body) resolve_node(ctx, is->body);
            /* elif branches */
            for (int i = 0; i < is->elif_count; i++) {
                resolve_expr(ctx, is->elif_conds[i]);
                if (is->elif_bodies[i]) resolve_node(ctx, is->elif_bodies[i]);
            }
            if (is->else_body) resolve_node(ctx, is->else_body);
            break;
        }

        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            resolve_expr(ctx, ws->condition);
            if (ws->body) resolve_node(ctx, ws->body);
            break;
        }

        case IRON_NODE_IN_ARENA: {  /* Phase 28 ARENA-02 (Plan 28-03) */
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)node;
            /* Resolve the arena expression in the current scope; the body is a
             * BLOCK that pushes its own scope. The lexical in-arena depth that
             * drives E0301 (ARENA-08) is tracked in typecheck.c, not here. */
            if (ia->arena_expr) resolve_expr(ctx, ia->arena_expr);
            if (ia->body) resolve_node(ctx, ia->body);
            break;
        }

        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->is_comptime) break;
            /* Resolve iterable in current scope (not the for's inner scope) */
            resolve_expr(ctx, fs->iterable);
            if (fs->pool_expr) resolve_expr(ctx, fs->pool_expr);
            push_scope(ctx, IRON_SCOPE_BLOCK);
            /* Define loop variable in the inner scope. It is a fresh copy of
             * the current element, so it is immutable: a mutating method call
             * or field write on it would silently change only the copy. Index
             * the collection (`xs[i].m()`) to mutate elements in place. */
            Iron_Span var_span = fs->span; /* use for-stmt span for the var */
            define_sym(ctx, fs->var_name, IRON_SYM_VARIABLE, node, var_span,
                       /*is_mutable=*/false, /*is_private=*/false);
            if (fs->var_name2)
                define_sym(ctx, fs->var_name2, IRON_SYM_VARIABLE, node, var_span,
                           /*is_mutable=*/false, /*is_private=*/false);
            if (fs->body) resolve_node(ctx, fs->body);
            pop_scope(ctx);
            break;
        }

        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            if (ms->is_comptime) break;
            resolve_expr(ctx, ms->subject);
            for (int i = 0; i < ms->case_count; i++) {
                if (ms->cases[i]) resolve_node(ctx, ms->cases[i]);
            }
            if (ms->else_body) resolve_node(ctx, ms->else_body);
            break;
        }

        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)node;
            push_scope(ctx, IRON_SCOPE_BLOCK);
            if (mc->pattern) {
                bool prev_pat = ctx->in_match_pattern;
                ctx->in_match_pattern = mc->pattern->kind == IRON_NODE_IDENT;
                resolve_node(ctx, mc->pattern);
                ctx->in_match_pattern = prev_pat;
            }
            if (mc->body) resolve_node(ctx, mc->body);
            pop_scope(ctx);
            break;
        }

        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
            /* No names to resolve. */
            break;

        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            /* Phase 32 DEFER-01: the defer body is a general statement
             * (block / return / call / assignment / `free`). resolve_node
             * dispatches every node kind — and the IRON_NODE_BLOCK arm pushes
             * its own child scope — so locals declared inside `defer { ... }`
             * resolve correctly (Pitfall 5). */
            resolve_node(ctx, ds->expr);
            break;
        }

        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            resolve_expr(ctx, fs->expr);
            break;
        }

        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            resolve_expr(ctx, ls->expr);
            /* Phase 21 POL-05: mark the symbol as intentionally leaked. */
            if (ls->expr && ls->expr->kind == IRON_NODE_IDENT) {
                Iron_Ident *id = (Iron_Ident *)ls->expr;
                if (id->resolved_sym) {
                    id->resolved_sym->is_leaked = true;
                }
            }
            break;
        }

        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            if (ss->pool_expr) resolve_expr(ctx, ss->pool_expr);
            if (ss->body) resolve_node(ctx, ss->body);
            break;
        }

        /* ── Expressions ──────────────────────────────────────────────────── */

        case IRON_NODE_INT_LIT:
        case IRON_NODE_FLOAT_LIT:
        case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT:
        case IRON_NODE_NULL_LIT:
            /* Literals have no identifiers to resolve */
            break;

        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)node;
            resolve_node_list(ctx, is->parts, is->part_count);
            break;
        }

        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)node;
            resolve_expr(ctx, be->left);
            resolve_expr(ctx, be->right);
            break;
        }

        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
            resolve_expr(ctx, ue->operand);
            break;
        }

        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT ||
                !SIMD_NAME_START(((Iron_Ident *)ce->callee)->name) ||
                !is_written_out_type_ident(ce->callee))
                resolve_expr(ctx, ce->callee);
            resolve_node_list(ctx, ce->args, ce->arg_count);
            break;
        }

        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            if (mc->object && mc->object->kind == IRON_NODE_IDENT &&
                SIMD_NAME_START(((Iron_Ident *)mc->object)->name) &&
                is_written_out_type_ident(mc->object)) {
                resolve_node_list(ctx, mc->args, mc->arg_count);
                break;
            }
            /* With no declaration named init, P.init(args) is the field-wise
             * P(args). Rewrite before inference, so written and inferred type
             * arguments, privacy and lowering all use the ordinary call.
             * A value named P or a real method named init keeps its dispatch. */
            if (ctx->program && mc->method && !strcmp(mc->method, "init") && !mc->generic_arg_count) {
                Iron_Node *base = mc->object;
                if (base && base->kind == IRON_NODE_INDEX)
                    base = ((Iron_IndexExpr *)base)->object;
                const char *name = base && base->kind == IRON_NODE_IDENT
                    ? ((Iron_Ident *)base)->name : NULL;
                Iron_Symbol *sym = name ? iron_scope_lookup(ctx->current_scope, name) : NULL;
                if (sym && sym->sym_kind == IRON_SYM_TYPE && sym->decl_node &&
                    sym->decl_node->kind == IRON_NODE_OBJECT_DECL) {
                    if (!ctx->methods)
                        ctx->methods = iron_method_index_new(ctx->program->decls,
                                                             ctx->program->decl_count);
                    if (!iron_method_index_find(ctx->methods, name, "init", NULL)) {
                        _Static_assert(sizeof(Iron_CallExpr) <= sizeof(Iron_MethodCallExpr),
                                       "field-wise construction must fit a method call");
                        Iron_CallExpr call = {.span = mc->span, .kind = IRON_NODE_CALL,
                                              .callee = mc->object, .args = mc->args,
                                              .arg_count = mc->arg_count};
                        memcpy(node, &call, sizeof(call));
                        resolve_expr(ctx, node);
                        break;
                    }
                }
            }
            /* `Enum.lowercase_variant(args)` is deliberately parsed as a
             * method call so syntax-only tooling keeps static calls in their
             * natural shape. Once the receiver resolves to an enum, rewrite
             * the same-size node into the enum construction expected by the
             * type checker and lowering pipeline. */
            if (mc->object && mc->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *obj_id = (Iron_Ident *)mc->object;
                Iron_Symbol *obj_sym = iron_scope_lookup(ctx->current_scope, obj_id->name);
                if (obj_sym && obj_sym->sym_kind == IRON_SYM_ENUM) {
                    _Static_assert(sizeof(Iron_EnumConstruct) <= sizeof(Iron_MethodCallExpr),
                                   "method-call-to-enum-construct rewrite requires size fit");
                    Iron_Span span = mc->span;
                    const char *enum_name = obj_id->name;
                    const char *variant_name = mc->method;
                    Iron_Node **args = mc->args;
                    int arg_count = mc->arg_count;
                    bool is_generated = mc->is_generated;
                    Iron_EnumConstruct *ec = (Iron_EnumConstruct *)mc;
                    ec->span = span;
                    ec->kind = IRON_NODE_ENUM_CONSTRUCT;
                    ec->resolved_type = NULL;
                    ec->enum_name = enum_name;
                    ec->variant_name = variant_name;
                    ec->args = args;
                    ec->arg_count = arg_count;
                    ec->reserved_flags[0] = true;
                    ec->reserved_flags[1] = is_generated;
                    ec->in_reflection_body = obj_id->in_reflection_body;
                    ec->reserved_generic_args = NULL;
                    ec->reserved_generic_arg_count = 0;
                    resolve_expr(ctx, (Iron_Node *)ec);
                    break;
                }
            }
            /* Phase 25 UNCK-06 (Plan 25-02): Ptr.offset / Ptr.diff are
             * compiler builtins accessed through the synthetic "Ptr" namespace.
             * "Ptr" is NOT a user-defined identifier — skip the normal
             * resolve_expr path that would emit E0200 "undefined identifier".
             */
            bool is_ptr_builtin_call =
                mc->object && mc->object->kind == IRON_NODE_IDENT &&
                mc->method &&
                ((Iron_Ident *)mc->object)->name &&
                strcmp(((Iron_Ident *)mc->object)->name, "Ptr") == 0 &&
                (strcmp(mc->method, "offset") == 0 || strcmp(mc->method, "diff") == 0 ||
                 strcmp(mc->method, "of") == 0 || strcmp(mc->method, "cast") == 0);
            /* `Hint.likely(c)`, `Float.from_bits(u)`, `String.from_utf8(b)`,
             * `StringBuilder.new()`: compiler intrinsics on a type name
             * (analyzer/intrinsics.h) that need no import. */
            bool is_static_intrinsic = false;
            if (mc->object && mc->object->kind == IRON_NODE_IDENT && mc->method &&
                ((Iron_Ident *)mc->object)->name) {
                const char *tn = ((Iron_Ident *)mc->object)->name;
                bool hint = strcmp(tn, "Hint") == 0;
                bool num = strcmp(tn, "Float") == 0 || strcmp(tn, "Float32") == 0 ||
                           strcmp(tn, "Float64") == 0 || strcmp(tn, "Int") == 0 ||
                           strcmp(tn, "Int8") == 0 || strcmp(tn, "Int16") == 0 ||
                           strcmp(tn, "Int32") == 0 || strcmp(tn, "Int64") == 0;
                unsigned recv = !strcmp(tn, "Simd") ? IRON_INTR_RECV_SIMD_NS : !strcmp(tn, "Target") ? IRON_INTR_RECV_TARGET : hint ? IRON_INTR_RECV_HINT
                              : num ? (IRON_INTR_RECV_FLOAT | IRON_INTR_RECV_SIGNED)
                              : strcmp(tn, "String") == 0 ? IRON_INTR_RECV_STRING : 0;
                is_static_intrinsic = recv && iron_intrinsic_find(mc->method, recv, true) &&
                                      !iron_scope_lookup(ctx->current_scope, tn);
            }
            if (!is_ptr_builtin_call && !is_static_intrinsic) {
                resolve_expr(ctx, mc->object);
            }
            resolve_node_list(ctx, mc->args, mc->arg_count);
            break;
        }

        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)node;
            if (fa->object && fa->object->kind == IRON_NODE_IDENT) {
                const char *ns = ((Iron_Ident *)fa->object)->name;
                if (ns && (!strcmp(ns, "Target") || !strcmp(ns, "CpuFeature")) &&
                    !iron_scope_lookup(ctx->current_scope, ns)) break;
            }
            if (fa->is_enum_candidate && fa->object &&
                fa->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *obj_id = (Iron_Ident *)fa->object;
                Iron_Symbol *obj_sym = iron_scope_lookup(ctx->current_scope, obj_id->name);
                if (obj_sym && obj_sym->sym_kind == IRON_SYM_ENUM) {
                    Iron_Span span = fa->span;
                    const char *enum_name = obj_id->name;
                    const char *variant_name = fa->field;
                    bool is_generated = fa->is_generated;
                    Iron_EnumConstruct *ec = (Iron_EnumConstruct *)fa;
                    ec->span = span;
                    ec->kind = IRON_NODE_ENUM_CONSTRUCT;
                    ec->resolved_type = NULL;
                    ec->enum_name = enum_name;
                    ec->variant_name = variant_name;
                    ec->args = NULL;
                    ec->arg_count = 0;
                    ec->reserved_flags[0] = false;
                    ec->reserved_flags[1] = is_generated;
                    ec->in_reflection_body = obj_id->in_reflection_body;
                    ec->reserved_generic_args = NULL;
                    ec->reserved_generic_arg_count = 0;
                    resolve_expr(ctx, (Iron_Node *)ec);
                    break;
                }
            }
            /* Phase 20 OQ-D + Phase 33 STDLIB-10: skip resolve when the
             * field access is on the synthetic "Ptr" namespace (Ptr.cast /
             * Ptr.offset / Ptr.diff compiler builtins). The typechecker's
             * dedicated Ptr.cast dispatch (typecheck.c) reads the field name
             * directly off the AST without needing a resolved object. */
            if (fa->object && fa->object->kind == IRON_NODE_IDENT) {
                Iron_Ident *obj_id = (Iron_Ident *)fa->object;
                if (obj_id->name && strcmp(obj_id->name, "Ptr") == 0) {
                    break;
                }
            }
            resolve_expr(ctx, fa->object);
            break;
        }

        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ie = (Iron_IndexExpr *)node;
            /* `Simd[UInt8, 16]` and `Mask[UInt8, 16]` written where a value
             * or a type argument goes: the names have no symbol. The type
             * checker reads the type from the brackets and reports every
             * other use; a declaration or binding of the name wins. The
             * object is left with no symbol, which is how the checker
             * tells the two apart. */
            if (!is_written_out_builtin_type(ctx, ie->object))
                resolve_bracket_operand(ctx, ie->object);
            resolve_bracket_operand(ctx, ie->index);
            break;
        }

        case IRON_NODE_SLICE: {
            Iron_SliceExpr *se = (Iron_SliceExpr *)node;
            resolve_expr(ctx, se->object);
            resolve_expr(ctx, se->start);
            resolve_expr(ctx, se->end);
            break;
        }

        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)node;
            push_scope(ctx, IRON_SCOPE_FUNCTION);
            for (int i = 0; i < le->param_count; i++) {
                Iron_Param *p = (Iron_Param *)le->params[i];
                Iron_Symbol *ps = iron_symbol_create(ctx->arena, p->name,
                                                      IRON_SYM_PARAM,
                                                      le->params[i], p->span);
                /* HARD-09 CR-03: skip this param on arena OOM. */
                if (!ps) { ctx->in_error_recovery = true; continue; }
                ps->is_mutable = p->is_var;
                iron_scope_define(ctx->current_scope, ctx->arena, ps);
            }
            if (le->body) resolve_node(ctx, le->body);
            pop_scope(ctx);
            break;
        }

        case IRON_NODE_HEAP: {
            Iron_HeapExpr *he = (Iron_HeapExpr *)node;
            /* `heap(in: a)`: the arena is a name like any other (left
             * unresolved, a spawn or parallel for body did not capture it) */
            if (he->arena_expr) resolve_expr(ctx, he->arena_expr);
            resolve_expr(ctx, he->inner);
            break;
        }

        case IRON_NODE_RC: {
            Iron_RcExpr *re = (Iron_RcExpr *)node;
            resolve_expr(ctx, re->inner);
            break;
        }

        case IRON_NODE_WEAK_RC_NULL:
            /* Phase 27 POL-08 (Plan 27-02): leaf — no symbols to resolve. */
            break;

        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *ce = (Iron_ComptimeExpr *)node;
            resolve_expr(ctx, ce->inner);
            break;
        }

        case IRON_NODE_IS: {
            Iron_IsExpr *ie = (Iron_IsExpr *)node;
            resolve_expr(ctx, ie->expr);
            break;
        }

        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)node;
            resolve_expr(ctx, ae->handle);
            break;
        }

        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)node;
            /* Resolve type_name as an identifier lookup */
            Iron_Symbol *type_sym = iron_scope_lookup(ctx->current_scope, ce->type_name);
            if (!type_sym) {
                emit_undefined(ctx, ce->type_name, ce->span);
            }
            resolve_node_list(ctx, ce->args, ce->arg_count);
            break;
        }

        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)node;
            if (al->size) resolve_expr(ctx, al->size);
            resolve_node_list(ctx, al->elements, al->element_count);
            break;
        }

        case IRON_NODE_PATTERN: {
            Iron_Pattern *pat = (Iron_Pattern *)node;
            /* If fully-qualified (Shape.Circle), validate enum exists in scope */
            if (pat->enum_name) {
                Iron_Symbol *esym = iron_scope_lookup(ctx->current_scope, pat->enum_name);
                pat->interface_qualifier = esym && esym->sym_kind == IRON_SYM_INTERFACE;
                if (pat->interface_qualifier) {
                    char msg[384], help[384];
                    const char *name = pat->variant_name ? pat->variant_name : "";
                    const char *binding = pat->binding_count == 1 && pat->binding_names
                        ? pat->binding_names[0] : NULL;
                    snprintf(msg, sizeof(msg), "an interface cannot qualify a match arm: '%s.%s'",
                             pat->enum_name, name);
                    snprintf(help, sizeof(help), "name the implementor without the interface: write `%s%s%s%s`",
                             name, pat->binding_count ? "(" : "",
                             pat->binding_count ? (binding ? binding : "_") : "",
                             pat->binding_count ? ")" : "");
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNKNOWN_VARIANT, pat->span, msg, help);
                    goto define_bindings;
                }
                if (!esym || esym->sym_kind != IRON_SYM_ENUM) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "unknown enum '%s'", pat->enum_name);
                    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    if (!msg_copy) { /* HARD-09 REPLACE (resolve.c:resolve_expr PATTERN unknown-enum msg) */ msg_copy = "analyzer error"; }
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNKNOWN_VARIANT, pat->span,
                                   msg_copy, iron_did_you_mean(ctx->arena,
                                       iron_best_typo_candidate(ctx->current_scope, ctx->arena,
                                                                pat->enum_name)));
                    /* Still declare the bindings: each use of them was
                     * reported again as an undefined identifier. */
                    goto define_bindings;
                }
                /* Validate variant exists in the enum */
                /* PROT-03 row 22 (AUDIT-01 M-severity): IRON_SYM_ENUM's
                 * decl_node should always be IRON_NODE_ENUM_DECL. The
                 * upstream sym_kind check above guarantees the symbol
                 * shape; assert kind on the decl_node before the cast so
                 * any future drift (e.g., a builtin enum with NULL
                 * decl_node, or a wrong-kind decl_node) aborts in Debug. */
                if (!esym->decl_node) break;
                /* HARD-10 REPLACE (audit row resolve.c:651):
                 * decl_node can be IRON_NODE_ERROR after parse recovery.
                 * Skip variant resolution gracefully instead of aborting. */
                if (esym->decl_node->kind != IRON_NODE_ENUM_DECL) {
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE,
                                   IRON_ERR_UNDEFINED_VAR, pat->span,
                                   "skipping pattern variant check on partially-parsed enum",
                                   NULL);
                    break;
                }
                Iron_EnumDecl *ed = (Iron_EnumDecl *)esym->decl_node;
                bool found = false;
                for (int i = 0; i < ed->variant_count; i++) {
                    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                    if (strcmp(ev->name, pat->variant_name) == 0) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "enum '%s' has no variant '%s'",
                             pat->enum_name, pat->variant_name);
                    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    if (!msg_copy) { /* HARD-09 REPLACE (resolve.c:resolve_expr PATTERN no-variant msg) */ msg_copy = "analyzer error"; }
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNKNOWN_VARIANT, pat->span,
                                   msg_copy, iron_enum_variant_help(ctx->arena, ed,
                                                                    pat->variant_name));
                    goto define_bindings;
                }
            }
        define_bindings:
            /* Introduce binding variables into current (arm) scope */
            for (int i = 0; i < pat->binding_count; i++) {
                const char *bname = pat->binding_names ? pat->binding_names[i] : NULL;
                if (!bname) {
                    /* Wildcard _ or nested pattern slot — recurse into nested pattern if present */
                    if (pat->nested_patterns && pat->nested_patterns[i]) {
                        resolve_node(ctx, pat->nested_patterns[i]);
                    }
                    continue;
                }
                /* Check for shadowing: look up in PARENT scope (arm scope's parent) */
                Iron_Symbol *outer = iron_scope_lookup(ctx->current_scope->parent, bname);
                if (outer) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "pattern binding '%s' shadows outer variable", bname);
                    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                    if (!msg_copy) { /* HARD-09 REPLACE (resolve.c:resolve_expr PATTERN shadow msg) */ msg_copy = "analyzer error"; }
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_BINDING_SHADOWS, pat->span,
                                   msg_copy, NULL);
                }
                /* Define binding as immutable variable in arm scope */
                define_sym(ctx, bname, IRON_SYM_VARIABLE, node, pat->span,
                           /*is_mutable=*/false, /*is_private=*/false);
            }
            break;
        }

        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
            /* Validate enum exists; if not, reclassify as method call / field access
             * (the parser's uppercase heuristic may have misidentified a module
             *  static call like Time.Timer(1.0) or a module constant like Log.DEBUG). */
            Iron_Symbol *esym = iron_scope_lookup(ctx->current_scope, ec->enum_name);
            if (!esym || esym->sym_kind != IRON_SYM_ENUM) {
                Iron_Ident *ident_node = (Iron_Ident *)iron_arena_alloc(
                    ctx->arena, sizeof(Iron_Ident), _Alignof(Iron_Ident));
                if (!ident_node) { /* HARD-09 REPLACE (resolve.c:resolve_expr ENUM_CONSTRUCT ident_node) */ return; }
                ident_node->kind = IRON_NODE_IDENT;
                ident_node->span = ec->span;
                ident_node->name = ec->enum_name;
                ident_node->resolved_type = NULL;
                ident_node->resolved_sym = esym;
                /* Judged by the file of the loop, not the field's (#1707). */
                ident_node->in_reflection_body = ec->in_reflection_body;
                const char *member = ec->variant_name;
                bool had_call_parentheses = ec->reserved_flags[0];
                bool is_generated = ec->reserved_flags[1];
                /* PROT-04 rewrite (ranks 7 and 8, AUDIT-01): allocate a fresh
                 * Iron_MethodCallExpr or Iron_FieldAccess node instead of
                 * reinterpreting Iron_EnumConstruct in place. The old pattern
                 * was layout-dependent UB: if any of the three struct types
                 * grew or reordered fields, the reinterpret would silently
                 * corrupt memory.
                 *
                 * Size fit: sizeof(Iron_MethodCallExpr) == sizeof(Iron_EnumConstruct)
                 * (both have identical 7-member layouts — verified by planner
                 * in src/parser/ast.h). sizeof(Iron_FieldAccess) <
                 * sizeof(Iron_EnumConstruct) (5 vs 7 members). The two
                 * _Static_asserts below fail the build immediately on any
                 * future struct-size regression, which is exactly what PROT-04
                 * is trying to prevent. */
                IRON_NODE_ASSERT_KIND(ec, IRON_NODE_ENUM_CONSTRUCT);
                /* WR-08: the _Static_asserts below prove the target layout
                 * fits in the source storage, so we populate the ec payload
                 * directly rather than round-tripping through a separate
                 * arena allocation. Local copies of the ec fields we need
                 * (span, args, arg_count) are captured before the cast-
                 * assignment to avoid aliasing issues when the target
                 * struct's layout overlaps the source fields. */
                if (had_call_parentheses) {
                    _Static_assert(sizeof(Iron_MethodCallExpr) <= sizeof(Iron_EnumConstruct),
                                   "enum-construct-to-method-call rewrite requires size fit");
                    Iron_Span    ec_span   = ec->span;
                    Iron_Node  **ec_args   = ec->args;
                    int          ec_argc   = ec->arg_count;
                    Iron_MethodCallExpr *mc_slot = (Iron_MethodCallExpr *)ec;
                    mc_slot->span          = ec_span;
                    mc_slot->kind          = IRON_NODE_METHOD_CALL;
                    mc_slot->resolved_type = NULL;
                    mc_slot->object        = (Iron_Node *)ident_node;
                    mc_slot->method        = member;
                    mc_slot->args          = ec_args;
                    mc_slot->arg_count     = ec_argc;
                    mc_slot->is_auto_deref        = false;
                    mc_slot->is_builtin_to_string = false;
                    mc_slot->is_builtin_copy      = false;
                    mc_slot->is_ctor_desugar      = false;
                    mc_slot->intrinsic             = 0;
                    mc_slot->is_generated          = false;
                    mc_slot->is_memberwise         = false;
                    mc_slot->receiver_is_optional  = false;
                    mc_slot->is_value_copy         = false;
                    mc_slot->moves_binding         = false;
                    mc_slot->take_rejected         = false;
                    mc_slot->moves_place           = false;
                    mc_slot->receiver_is_arg       = false;
                    mc_slot->generic_args         = NULL;
                    mc_slot->generic_arg_count    = 0;
                    mc_slot->is_generated         = is_generated;
                    resolve_expr(ctx, (Iron_Node *)ec);
                } else {
                    _Static_assert(sizeof(Iron_FieldAccess) <= sizeof(Iron_EnumConstruct),
                                   "enum-construct-to-field-access rewrite requires size fit");
                    Iron_Span    ec_span   = ec->span;
                    Iron_FieldAccess *fa_slot = (Iron_FieldAccess *)ec;
                    fa_slot->span          = ec_span;
                    fa_slot->kind          = IRON_NODE_FIELD_ACCESS;
                    fa_slot->resolved_type = NULL;
                    fa_slot->object        = (Iron_Node *)ident_node;
                    fa_slot->field         = member;
                    /* Phase 83-02: defensive default so downstream passes
                     * do not read uninitialized state if this rewrite is
                     * ever exercised before typecheck. */
                    fa_slot->is_pub_access = false;
                    resolve_expr(ctx, (Iron_Node *)ec);
                }
                break;
            }
            /* Validate variant exists */
            /* PROT-03 row 23 (AUDIT-01 M-severity): same pattern as row 22 —
             * assert IRON_NODE_ENUM_DECL before casting esym->decl_node. */
            if (!esym->decl_node) break;
            /* HARD-10 REPLACE (audit row resolve.c:775):
             * decl_node can be IRON_NODE_ERROR after parse recovery.
             * Skip variant validation gracefully. */
            if (esym->decl_node->kind != IRON_NODE_ENUM_DECL) {
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE,
                               IRON_ERR_UNDEFINED_VAR, ec->span,
                               "skipping enum-construct check on partially-parsed enum",
                               NULL);
                break;
            }
            Iron_EnumDecl *ed = (Iron_EnumDecl *)esym->decl_node;
            bool found = false;
            for (int i = 0; i < ed->variant_count; i++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                if (strcmp(ev->name, ec->variant_name) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                char msg[256];
                snprintf(msg, sizeof(msg), "enum '%s' has no variant '%s'",
                         ec->enum_name, ec->variant_name);
                const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
                if (!msg_copy) { /* HARD-09 REPLACE (resolve.c:resolve_expr ENUM_CONSTRUCT no-variant msg) */ msg_copy = "analyzer error"; }
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNKNOWN_VARIANT, ec->span,
                               msg_copy, iron_enum_variant_help(ctx->arena, ed,
                                                                ec->variant_name));
                break;
            }
            /* Resolve arg expressions */
            for (int i = 0; i < ec->arg_count; i++) {
                if (ec->args[i]) resolve_expr(ctx, ec->args[i]);
            }
            break;
        }

        /* ── Top-level declarations (no inner resolution needed here) ──────── */
        case IRON_NODE_OBJECT_DECL:
        case IRON_NODE_INTERFACE_DECL:
        case IRON_NODE_ENUM_DECL:
        case IRON_NODE_IMPORT_DECL:
            /* Already handled in Pass 1; nothing to walk for resolution */
            break;

        /* ── Structural helpers ───────────────────────────────────────────── */
        case IRON_NODE_PARAM:
        case IRON_NODE_FIELD:
        case IRON_NODE_TYPE_ANNOTATION:
        case IRON_NODE_ENUM_VARIANT:
            /* No identifier resolution needed inside these */
            break;

        case IRON_NODE_MATCH_EXPR:  /* reported by iron_match_value_lower */
        case IRON_NODE_ERROR:
        case IRON_NODE_PROGRAM:
            /* Should not appear in isolation; handled at entry point */
            break;

        case IRON_NODE_COUNT:
            /* sentinel — never a real node kind */
            break;
    }
}

/* ── Global initialization order ─────────────────────────────────────────── */

/* Globals are visible throughout the file (manual 5), so an initializer may
 * read a global declared after it, directly or through the functions it
 * calls. They are initialized before main in an order where each one's
 * initializer runs after those of the globals it reads; declaration order
 * among the rest. Initializers that depend on each other are an error
 * (E0345, reported by global_order.c): no order initializes them all before
 * they are read.
 *
 * The dependencies come from the resolved identifiers of the initializer
 * and, transitively, of the functions it names (hard edges, also used to
 * find cycles). A method call is not resolved yet: every method of that
 * name, and the init of a constructed object, adds soft edges, used for
 * the order only when they do not close a cycle. The program's declaration
 * list is reordered (only the globals' slots), and every later stage
 * initializes in that order. */

typedef struct { Iron_Node *key; int value; } GlobalIdxEntry;
typedef struct { Iron_Node *key; int value; } GdepNodeEntry;
/* Declarations by a name, in declaration order. */
typedef struct { char *key; Iron_Node **value; } GdepNameEntry;
typedef struct { char *key; int value; } GdepGroupEntry;

/* A node of the dependency graph: a function or method (its body), a
 * global's initializer, or a group (every method of a name, the inits of a
 * type), which stands for its members at each call. The globals a node
 * reaches do not depend on the global being ordered, so they are computed
 * once per strongly connected component and shared: `res[0]` over hard
 * edges only (function references), `res[1]` over every edge. */
typedef struct {
    Iron_Node  *decl;       /* NULL for a group */
    bool        scanned;
    int        *globals;    /* globals the body names directly */
    int        *hard;       /* functions the body names */
    int        *soft;       /* groups the body calls or constructs; a group's members */
    int         ix[2], low[2];
    bool        on_stack[2];
    uint64_t   *res[2];     /* bitset of globals; NULL when empty */
} GdepNode;

typedef struct {
    Iron_Program   *program;
    GlobalIdxEntry *gidx;
    GdepNameEntry  *methods_by_name;   /* every method, by method name */
    GdepNameEntry  *inits_by_type;     /* the inits of each type */
    GdepNode       *nodes;
    GdepNodeEntry  *node_of;           /* decl or initializer -> node */
    GdepGroupEntry *method_groups;
    GdepGroupEntry *init_groups;
    int            *stack;
    int             counter;
    int             words;             /* uint64_t words in a bitset */
    uint64_t      **bitsets;           /* every bitset allocated */
    int             cur;               /* node being scanned */
} GlobalDepCtx;

static int gdep_node(GlobalDepCtx *g, Iron_Node *decl) {
    ptrdiff_t i = hmgeti(g->node_of, decl);
    if (i >= 0) return g->node_of[i].value;
    GdepNode n;
    memset(&n, 0, sizeof(n));
    n.decl = decl;
    n.ix[0] = n.ix[1] = -1;
    arrput(g->nodes, n);
    int id = (int)arrlen(g->nodes) - 1;
    hmput(g->node_of, decl, id);
    return id;
}

/* The group of `name`'s declarations in `by_name`, or -1 when there are none. */
static int gdep_group(GlobalDepCtx *g, GdepGroupEntry **groups, GdepNameEntry *by_name,
                      const char *name) {
    GdepGroupEntry *ge = shgetp_null(*groups, name);
    if (ge) return ge->value;
    GdepNameEntry *e = shgetp_null(by_name, name);
    int id = -1;
    if (e && arrlen(e->value) > 0) {
        GdepNode n;
        memset(&n, 0, sizeof(n));
        n.scanned = true;
        n.ix[0] = n.ix[1] = -1;
        arrput(g->nodes, n);
        id = (int)arrlen(g->nodes) - 1;
        for (ptrdiff_t i = 0; i < arrlen(e->value); i++) {
            int m = gdep_node(g, e->value[i]);
            arrput(g->nodes[id].soft, m);
        }
    }
    shput(*groups, name, id);
    return id;
}

static bool gdep_visit(Iron_Visitor *v, Iron_Node *node) {
    GlobalDepCtx *g = (GlobalDepCtx *)v->ctx;
    if (node->kind == IRON_NODE_IDENT) {
        Iron_Symbol *sym = ((Iron_Ident *)node)->resolved_sym;
        if (!sym || !sym->decl_node) return true;
        ptrdiff_t gi = hmgeti(g->gidx, sym->decl_node);
        if (gi >= 0) {
            arrput(g->nodes[g->cur].globals, g->gidx[gi].value);
        } else if (sym->sym_kind == IRON_SYM_FUNCTION &&
                   sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
            int f = gdep_node(g, sym->decl_node);
            arrput(g->nodes[g->cur].hard, f);
        } else if (sym->sym_kind == IRON_SYM_TYPE && sym->name) {
            int t = gdep_group(g, &g->init_groups, g->inits_by_type, sym->name);
            if (t >= 0) arrput(g->nodes[g->cur].soft, t);
        }
    } else if (node->kind == IRON_NODE_METHOD_CALL) {
        const char *m = ((Iron_MethodCallExpr *)node)->method;
        int mg = m ? gdep_group(g, &g->method_groups, g->methods_by_name, m) : -1;
        if (mg >= 0) arrput(g->nodes[g->cur].soft, mg);
    }
    return true;
}

/* Record what a node's body names: globals, functions, method and init groups. */
static void gdep_scan(GlobalDepCtx *g, int id) {
    if (g->nodes[id].scanned) return;
    g->nodes[id].scanned = true;
    Iron_Node *decl = g->nodes[id].decl;
    Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)decl)->body
                    : decl->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)decl)->body
                    : decl;
    if (!body) return;
    int saved = g->cur;
    g->cur = id;
    Iron_Visitor v = { .ctx = g, .visit_node = gdep_visit, .post_visit = NULL };
    iron_ast_walk(body, &v);
    g->cur = saved;
}

/* Union into *acc (shared until it must change; *owned says it is ours). */
static void gdep_union(GlobalDepCtx *g, uint64_t **acc, bool *owned, const uint64_t *src,
                       int global) {
    if (src && (*acc == src)) return;
    if (!src && global < 0) return;
    if (!*acc && src) { *acc = (uint64_t *)src; *owned = false; return; }
    if (!*owned) {
        uint64_t *fresh = (uint64_t *)calloc((size_t)g->words, sizeof(uint64_t));
        if (!fresh) iron_oom_abort("resolve.c:gdep_union");
        if (*acc) memcpy(fresh, *acc, (size_t)g->words * sizeof(uint64_t));
        arrput(g->bitsets, fresh);
        *acc = fresh;
        *owned = true;
    }
    if (src) for (int w = 0; w < g->words; w++) (*acc)[w] |= src[w];
    if (global >= 0) (*acc)[global / 64] |= (uint64_t)1 << (global % 64);
}

/* Tarjan's algorithm over hard edges (mode 0) or every edge (mode 1): the
 * globals reachable from each node, one set per component. */
static void gdep_reach(GlobalDepCtx *g, int v, int mode) {
    gdep_scan(g, v);
    g->nodes[v].ix[mode] = g->nodes[v].low[mode] = g->counter++;
    arrput(g->stack, v);
    g->nodes[v].on_stack[mode] = true;
    for (int pass = 0; pass <= mode; pass++) {
        for (ptrdiff_t i = 0; i < arrlen(pass ? g->nodes[v].soft : g->nodes[v].hard); i++) {
            int w = (pass ? g->nodes[v].soft : g->nodes[v].hard)[i];
            if (g->nodes[w].ix[mode] < 0) {
                gdep_reach(g, w, mode);
                if (g->nodes[w].low[mode] < g->nodes[v].low[mode])
                    g->nodes[v].low[mode] = g->nodes[w].low[mode];
            } else if (g->nodes[w].on_stack[mode] &&
                       g->nodes[w].ix[mode] < g->nodes[v].low[mode]) {
                g->nodes[v].low[mode] = g->nodes[w].ix[mode];
            }
        }
    }
    if (g->nodes[v].low[mode] != g->nodes[v].ix[mode]) return;
    /* v roots a component: its members are on the stack above it, and a
     * member's successor still on the stack is in the component (one
     * further down would have lowered v's link). Every other successor's
     * component is complete. */
    ptrdiff_t base = arrlen(g->stack) - 1;
    while (g->stack[base] != v) base--;
    uint64_t *acc = NULL;
    bool owned = false;
    for (ptrdiff_t k = base; k < arrlen(g->stack); k++) {
        int mi = g->stack[k];
        for (ptrdiff_t i = 0; i < arrlen(g->nodes[mi].globals); i++)
            gdep_union(g, &acc, &owned, NULL, g->nodes[mi].globals[i]);
        for (int pass = 0; pass <= mode; pass++) {
            int *succ = pass ? g->nodes[mi].soft : g->nodes[mi].hard;
            for (ptrdiff_t i = 0; i < arrlen(succ); i++)
                if (!g->nodes[succ[i]].on_stack[mode])
                    gdep_union(g, &acc, &owned, g->nodes[succ[i]].res[mode], -1);
        }
    }
    for (ptrdiff_t k = base; k < arrlen(g->stack); k++)
        g->nodes[g->stack[k]].on_stack[mode] = false;
    for (ptrdiff_t k = base; k < arrlen(g->stack); k++)
        g->nodes[g->stack[k]].res[mode] = acc;
    arrsetlen(g->stack, base);
}

static void gdep_name_add(GdepNameEntry **map, const char *name, Iron_Node *d) {
    GdepNameEntry *e = shgetp_null(*map, name);
    if (e) {
        arrput(e->value, d);
        return;
    }
    Iron_Node **list = NULL;
    arrput(list, d);
    shput(*map, name, list);
}

static void gdep_name_free(GdepNameEntry **map) {
    for (ptrdiff_t i = 0; i < shlen(*map); i++) arrfree((*map)[i].value);
    shfree(*map);
}

static Iron_Node *global_init_of(Iron_Node *d) {
    return d->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)d)->init
                                         : ((Iron_VarDecl *)d)->init;
}

/* Kahn's algorithm over `use_soft` ? hard+soft : hard edges, taking the
 * earliest declared ready global each step. Returns how many were placed
 * (into order[]). */
static int gdep_sort(int n, int **hard, int **soft, bool use_soft, int *order) {
    int placed = 0;
    bool *done = (bool *)calloc((size_t)n, sizeof(bool));
    if (!done) return 0;
    while (placed < n) {
        int pick = -1;
        for (int i = 0; i < n && pick < 0; i++) {
            if (done[i]) continue;
            bool ready = true;
            for (int k = 0; ready && k < (int)arrlen(hard[i]); k++)
                if (!done[hard[i][k]]) ready = false;
            for (int k = 0; ready && use_soft && k < (int)arrlen(soft[i]); k++)
                if (soft[i][k] != i && !done[soft[i][k]]) ready = false;
            if (ready) pick = i;
        }
        if (pick < 0) break;
        done[pick] = true;
        order[placed++] = pick;
    }
    free(done);
    return placed;
}

static void order_global_inits(Iron_Program *program) {
    int *slots = NULL;   /* decl indices of the globals, in declaration order */
    GlobalDepCtx g = { .program = program };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if ((d->kind == IRON_NODE_VAL_DECL && (((Iron_ValDecl *)d)->name ||
                                               ((Iron_ValDecl *)d)->binding_count > 0)) ||
            (d->kind == IRON_NODE_VAR_DECL && ((Iron_VarDecl *)d)->name)) {
            hmput(g.gidx, d, (int)arrlen(slots));
            arrput(slots, i);
        }
    }
    int n = (int)arrlen(slots);
    if (n == 0) { hmfree(g.gidx); arrfree(slots); return; }
    sh_new_strdup(g.methods_by_name);
    sh_new_strdup(g.inits_by_type);
    sh_new_strdup(g.method_groups);
    sh_new_strdup(g.init_groups);
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (md->method_name) gdep_name_add(&g.methods_by_name, md->method_name, d);
        if (md->is_init && md->type_name) gdep_name_add(&g.inits_by_type, md->type_name, d);
    }
    int **hard_deps = (int **)calloc((size_t)n, sizeof(int *));
    int **soft_deps = (int **)calloc((size_t)n, sizeof(int *));
    int *order = (int *)calloc((size_t)n, sizeof(int));
    if (!hard_deps || !soft_deps || !order) goto out;
    g.words = (n + 63) / 64;
    /* Each global depends on what its initializer reaches: through
     * functions it names (hard), and through any call (soft). */
    for (int k = 0; k < n; k++) {
        Iron_Node *init = global_init_of(program->decls[slots[k]]);
        if (!init) continue;
        int id = gdep_node(&g, init);
        for (int mode = 0; mode < 2; mode++)
            if (g.nodes[id].ix[mode] < 0) gdep_reach(&g, id, mode);
        const uint64_t *h = g.nodes[id].res[0], *a = g.nodes[id].res[1];
        for (int w = 0; w < g.words; w++) {
            uint64_t hw = h ? h[w] : 0, sw = (a ? a[w] : 0) & ~hw;
            for (; hw; hw &= hw - 1) arrput(hard_deps[k], w * 64 + __builtin_ctzll(hw));
            for (; sw; sw &= sw - 1) arrput(soft_deps[k], w * 64 + __builtin_ctzll(sw));
        }
    }
    if (gdep_sort(n, hard_deps, soft_deps, true, order) < n) {
        int placed = gdep_sort(n, hard_deps, soft_deps, false, order);
        if (placed < n) {
            /* Initializers that depend on each other: the declaration
             * order stays, and the analyzer reports the cycle (E0345,
             * global_order.c) once the program type-checks. */
            goto out;
        }
    }
    {
        Iron_Node **sorted = (Iron_Node **)calloc((size_t)n, sizeof(Iron_Node *));
        if (sorted) {
            for (int k = 0; k < n; k++) sorted[k] = program->decls[slots[order[k]]];
            for (int k = 0; k < n; k++) program->decls[slots[k]] = sorted[k];
            free(sorted);
        }
    }
out:
    for (int k = 0; k < n; k++) {
        if (hard_deps) arrfree(hard_deps[k]);
        if (soft_deps) arrfree(soft_deps[k]);
    }
    free(hard_deps);
    free(soft_deps);
    free(order);
    for (ptrdiff_t i = 0; i < arrlen(g.nodes); i++) {
        arrfree(g.nodes[i].globals);
        arrfree(g.nodes[i].hard);
        arrfree(g.nodes[i].soft);
    }
    arrfree(g.nodes);
    for (ptrdiff_t i = 0; i < arrlen(g.bitsets); i++) free(g.bitsets[i]);
    arrfree(g.bitsets);
    arrfree(g.stack);
    hmfree(g.node_of);
    shfree(g.method_groups);
    shfree(g.init_groups);
    hmfree(g.gidx);
    gdep_name_free(&g.methods_by_name);
    gdep_name_free(&g.inits_by_type);
    arrfree(slots);
}

/* ── Phase 86 PATCH-02/04: program-global patch registry ─────────────────── */

/* One entry per `patch object T { ... }` contribution. `target` is the
 * target type name (aliases od->target_type_name / od->name — same arena
 * strdup). `methods` is a stb_ds dynamic array of Iron_MethodDecl *
 * contributed by this patch body ONLY; the lookup path walks multiple
 * entries when several patches target the same type and flattens them
 * into a single array via a registry-owned concat buffer. */
typedef struct PatchEntry {
    const char       *target;
    Iron_MethodDecl **methods;
} PatchEntry;

/* One registry per Iron_Program. The struct layout is hidden from the
 * public API via the forward-declared Iron_TypePatchRegistry typedef in
 * resolve.h — callers only see the opaque handle. */
struct Iron_TypePatchRegistry {
    PatchEntry       *entries;           /* stb_ds */
    /* Scratch buffer for concat results from iron_type_patch_lookup.
     * Cached to keep the lookup result lifetime tied to the registry per
     * the API contract. Freed via arrfree at iron_type_patch_registry_free. */
    Iron_MethodDecl **lookup_scratch;    /* stb_ds */
};

/* Primitive target allowlist. Locked per Plan 86-02 <must_haves>: Int,
 * Int32, Float, String, Bool. Targets outside this list that do not
 * resolve to a user-declared object emit E0254. Extend only via an
 * explicit Plan change; the allowlist is spec surface. */
static const char *const k_primitive_patch_targets[] = {
    "Int", "Int32", "Float", "String", "Bool"
};
static const int k_primitive_patch_target_count =
    (int)(sizeof(k_primitive_patch_targets) / sizeof(k_primitive_patch_targets[0]));

static bool patch_target_is_primitive(const char *name) {
    if (!name) return false;
    for (int i = 0; i < k_primitive_patch_target_count; i++) {
        if (strcmp(k_primitive_patch_targets[i], name) == 0) return true;
    }
    return false;
}

/* Return the stb_ds index of the entry whose target matches `name`, or
 * -1 if no entry exists yet. Linear scan; realistic programs have a
 * handful of patched targets. Promote to a hash if a benchmark motivates. */
static int patch_registry_find_entry(Iron_TypePatchRegistry *reg,
                                      const char *name) {
    if (!reg || !name) return -1;
    for (ptrdiff_t i = 0; i < arrlen(reg->entries); i++) {
        if (reg->entries[i].target &&
            strcmp(reg->entries[i].target, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

Iron_TypePatchRegistry *iron_type_patch_registry_build(Iron_Program *program,
                                                       Iron_Scope    *global_scope,
                                                       Iron_Arena    *arena,
                                                       Iron_DiagList *diags) {
    (void)arena; /* registry itself is heap-owned via stb_ds; arena holds shared MethodDecl * */
    if (!program) return NULL;

    Iron_TypePatchRegistry *reg =
        (Iron_TypePatchRegistry *)malloc(sizeof(Iron_TypePatchRegistry));
    if (!reg) iron_oom_abort("resolve.c:iron_type_patch_registry_build reg");
    reg->entries        = NULL;
    reg->lookup_scratch = NULL;

    /* Pass A: register patch targets. Walk every top-level ObjectDecl with
     * is_patch=true; validate target (user object OR primitive allowlist);
     * emit E0254 on unknown targets and skip registration (the patch's
     * methods remain reachable via their MethodDecl nodes but are never
     * dispatched). */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (!od->is_patch) continue;
        const char *target = od->target_type_name ? od->target_type_name : od->name;
        if (!target) continue;

        bool target_is_user_object = false;
        if (global_scope) {
            /* A library file patches what the library declares; the
             * program patches what it can name. */
            Iron_Symbol *sym = iron_stdlib_origin_classify(d->span.filename) == 1 &&
                               !iron_origin_is_library_stub(d->span.filename)
                ? iron_scope_lookup_any(global_scope, target)
                : iron_scope_lookup(global_scope, target);
            /* Accept user objects (sym_kind=IRON_SYM_TYPE with decl_node pointing
             * at an OBJECT_DECL) — primitives also live under IRON_SYM_TYPE but
             * their decl_node is NULL; the primitive allowlist covers them
             * explicitly below so we do not confuse a patch on `Int64` (not in
             * the allowlist) with a valid user object. */
            if (sym && sym->sym_kind == IRON_SYM_TYPE && sym->decl_node &&
                sym->decl_node->kind == IRON_NODE_OBJECT_DECL) {
                target_is_user_object = true;
            }
        }
        bool target_is_primitive = patch_target_is_primitive(target);

        if (!target_is_user_object && !target_is_primitive) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "patch target '%s' not found (expected user type or "
                     "primitive Int/Int32/Float/String/Bool)",
                     target);
            const char *msg_copy = iron_arena_strdup(arena, msg, strlen(msg));
            if (!msg_copy) iron_oom_abort("resolve.c:patch target msg");
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR,
                           IRON_ERR_PATCH_TARGET_NOT_FOUND, od->span,
                           msg_copy, NULL);
            continue;
        }

        /* Reserve an entry if none exists for this target yet. Same-target
         * multi-patch is a single lookup-merge: each patch body contributes
         * its own PatchEntry; iron_type_patch_lookup flattens them. This
         * preserves declaration-order across patches for dispatch (Plan
         * 86-02 collision scan guarantees same-name uniqueness). */
        PatchEntry e;
        e.target  = target;
        e.methods = NULL;
        arrput(reg->entries, e);
    }

    /* Pass B: collect every patched MethodDecl * into the appropriate
     * entry. Plan 86-01's iron_parse_patch_decl flushed patched members
     * as top-level Iron_MethodDecl nodes via the extra_decls_out channel;
     * their type_name is set to the patch target. We attribute a method
     * to a patch entry when its type_name matches a registered patch
     * target AND a matching patch ObjectDecl precedes it in decl order.
     *
     * Attribution strategy: per top-level MethodDecl, we look for a patch
     * ObjectDecl on the same target whose span occurs before ours. If
     * there are N patch bodies on the same target, the nearest preceding
     * is_patch=true ObjectDecl on that target is the owning body; the
     * order-preserving walk naturally groups methods under their flushed
     * patch parent. Since the parser flushes the body's methods
     * immediately after the ObjectDecl, a simple "last patch target seen
     * before this method" state is sufficient.
     *
     * We still scan every entry, not every MethodDecl — keeps the
     * attribution deterministic even when parser output order changes. */
    const char *last_patch_target = NULL;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
            if (od->is_patch) {
                last_patch_target = od->target_type_name
                                    ? od->target_type_name : od->name;
            } else {
                last_patch_target = NULL;
            }
            continue;
        }
        if (d->kind != IRON_NODE_METHOD_DECL) {
            /* Classic func decls in between break the run; a classic
             * method on a non-patched type also clears the state. */
            if (d->kind != IRON_NODE_FUNC_DECL) last_patch_target = NULL;
            continue;
        }
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!last_patch_target || !md->type_name) continue;
        /* Only gather methods whose type_name matches the current patch
         * body's target — a safety net against accidental runs if the
         * flush order ever changes. */
        if (strcmp(md->type_name, last_patch_target) != 0) continue;

        int idx = patch_registry_find_entry(reg, last_patch_target);
        if (idx < 0) continue; /* unknown target — E0254 already emitted */
        arrput(reg->entries[idx].methods, md);
    }

    return reg;
}

Iron_MethodDecl **iron_type_patch_lookup(Iron_TypePatchRegistry *reg,
                                          const char              *target_type_name) {
    if (!reg || !target_type_name) return NULL;
    /* Reset the scratch buffer; preserve the caller contract by returning
     * a registry-owned pointer whose lifetime equals the registry. */
    arrsetlen(reg->lookup_scratch, 0);
    for (ptrdiff_t i = 0; i < arrlen(reg->entries); i++) {
        if (!reg->entries[i].target) continue;
        if (strcmp(reg->entries[i].target, target_type_name) != 0) continue;
        for (ptrdiff_t j = 0; j < arrlen(reg->entries[i].methods); j++) {
            arrput(reg->lookup_scratch, reg->entries[i].methods[j]);
        }
    }
    return reg->lookup_scratch;
}

void iron_type_patch_registry_free(Iron_TypePatchRegistry *reg) {
    if (!reg) return;
    for (ptrdiff_t i = 0; i < arrlen(reg->entries); i++) {
        arrfree(reg->entries[i].methods);
    }
    arrfree(reg->entries);
    arrfree(reg->lookup_scratch);
    free(reg);
}


/* ── Phase 4 Plan 04-01 (EDIT-07): unused-import post-pass walker ────────── */

/* Stdlib modules an `import` may name (src/stdlib/<name>.iron). */
static const char *const k_stdlib_modules[] = {
    "arena", "atomic", "binary", "box", "channel", "compress", "crypto", "csv", "decimal", "encoding", "filehandle", "float",
    "hashable", "hint", "http", "image", "int", "io", "json", "list", "log", "map", "math", "regex", "sqlite",
    "ml", "mutex", "mysql", "net", "os",
    "ptr", "raylib", "rwlock", "set", "string", "testing", "time", "url",
    "websocket", NULL
};

bool iron_is_stdlib_module(const char *name) {
    for (int i = 0; k_stdlib_modules[i]; i++)
        if (strcmp(name, k_stdlib_modules[i]) == 0) return true;
    return false;
}

/* Does `filename` contain the dotted module path as consecutive path
 * components (the last one may carry the .iron extension)? `lib` matches
 * src/lib.iron, `greeter` matches vendor/greeter/src/lib.iron, `a.b.c`
 * matches src/a/b/c.iron. */
bool iron_file_matches_module(const char *filename, const char *mod, const char *root) {
    /* In a package only the path below the package directory counts: a
     * single-file package is compiled from its absolute path, whose
     * directories above the package matched (#603). */
    size_t rl = root ? strlen(root) : 0;
    if (rl && strncmp(filename, root, rl) == 0 &&
        (filename[rl] == '/' || filename[rl] == '\\'))
        filename += rl + 1;
    char comps[64][128];
    int n = 0;
    const char *p = filename;
    while (*p && n < 64) {
        const char *e = p;
        while (*e && *e != '/' && *e != '\\') e++;
        size_t len = (size_t)(e - p);
        if (len >= 6 && strncmp(e - 5, ".iron", 5) == 0) len -= 5;
        else if (len >= 11 && strncmp(e - 10, ".iron-stub", 10) == 0) len -= 10;
        if (len > 0 && len < sizeof(comps[0])) {
            memcpy(comps[n], p, len);
            comps[n][len] = '\0';
            n++;
        }
        p = *e ? e + 1 : e;
    }
    char segs[16][128];
    int m = 0;
    const char *q = mod;
    while (*q && m < 16) {
        const char *e = strchr(q, '.');
        size_t len = e ? (size_t)(e - q) : strlen(q);
        if (len == 0 || len >= sizeof(segs[0])) return false;
        memcpy(segs[m], q, len);
        segs[m][len] = '\0';
        m++;
        q = e ? e + 1 : q + len;
    }
    for (int i = 0; i + m <= n; i++) {
        bool all = true;
        for (int k = 0; k < m && all; k++) all = strcmp(comps[i + k], segs[k]) == 0;
        if (all) return true;
    }
    return false;
}

/* An import must name a stdlib module or a source file of the build.
 * Skipped when the driver did not register stdlib origins (LSP buffers,
 * unit tests): there the set of files is not known. */
static void validate_imports(ResolveCtx *ctx, Iron_Program *program) {
    if (iron_stdlib_origin_classify(NULL) < 0) return;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_IMPORT_DECL) continue;
        Iron_ImportDecl *imp = (Iron_ImportDecl *)d;
        if (!imp->path) continue;
        bool found = iron_is_stdlib_module(imp->path);
        for (int j = 0; j < program->decl_count && !found; j++) {
            Iron_Node *o = program->decls[j];
            if (!o || !o->span.filename) continue;
            /* Registered stdlib files are not user modules; .iron-stub
             * companions of vendored library packages are. */
            size_t fl = strlen(o->span.filename);
            bool is_stub = fl > 10 &&
                           strcmp(o->span.filename + fl - 10, ".iron-stub") == 0;
            if (!is_stub && iron_stdlib_origin_classify(o->span.filename) != 0) continue;
            found = iron_file_matches_module(o->span.filename, imp->path, iron_comptime_package_root());
        }
        /* A package file without declarations (empty, or only imports and
         * comments) still exists: its `-- @file:` marker named it. */
        for (int j = 0; !found && iron_source_marker_get(j); j++) {
            const char *mf = iron_source_marker_get(j);
            if (iron_stdlib_origin_classify(mf) != 0) continue;
            found = iron_file_matches_module(mf, imp->path, iron_comptime_package_root());
        }
        if (found) continue;
        char msg[512];
        snprintf(msg, sizeof(msg), "module '%s' not found", imp->path);
        const char *mc = iron_arena_strdup(ctx->arena, msg, strlen(msg));
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                       IRON_ERR_IMPORT_NOT_FOUND, imp->span,
                       mc ? mc : "module not found",
                       "import a stdlib module (math, io, time, ...) or a file of "
                       "this package (src/<name>.iron, vendor/<name>/)");
    }
}

/* ── Entry point ─────────────────────────────────────────────────────────── */

static bool in_prelude(const char *file) {
    return iron_stdlib_origin_classify(file) == 1 && !iron_origin_is_library_stub(file);
}

/* The standard library modules a program names only after importing them
 * (manual 5.9). */
static const char *const k_import_modules[] = {
    "testing",
    "math", "io", "time", "log", "hint", "os", "atomic", "net", "http", "websocket", "url",
    "json", "crypto", "encoding", "mysql", "ml", "raylib", "decimal", "compress", "binary", "csv", "regex", "image", "sqlite", NULL
};

/* The module of k_import_modules that the prelude file `file` belongs to
 * (ml.iron and ml_*.iron are `ml`, regex_*.iron are `regex`), or NULL for a
 * file that is always there (string.iron, list.iron). */
static const char *prelude_file_module(const char *file) {
    if (!file) return NULL;
    const char *base = file;
    for (const char *p = file; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    const char *dot = strrchr(base, '.');
    size_t len = dot ? (size_t)(dot - base) : strlen(base);
    if (len >= 3 && strncmp(base, "ml_", 3) == 0) return "ml";
    if (len >= 6 && strncmp(base, "image_", 6) == 0) return "image";
    if (len >= 6 && strncmp(base, "regex_", 6) == 0) return "regex";
    if (len >= 7 && strncmp(base, "sqlite_", 7) == 0) return "sqlite";
    if (len >= 5 && strncmp(base, "time_", 5) == 0) return "time";
    for (int i = 0; k_import_modules[i]; i++)
        if (strlen(k_import_modules[i]) == len && strncmp(k_import_modules[i], base, len) == 0)
            return k_import_modules[i];
    return NULL;
}

/* An import makes a module available throughout the package. Count the
 * declarations the package names, including types used only in signatures
 * and patterns. The prelude's own dependencies do not count. */
typedef struct {
    Iron_Scope *global;
    uint64_t    used;       /* iron_module_bit of each */
} ImportUses;

_Static_assert(sizeof k_import_modules / sizeof k_import_modules[0] <= 65,
               "one bit for each module");

uint64_t iron_module_bit(const char *name, size_t len) {
    for (int i = 0; k_import_modules[i]; i++)
        if (strlen(k_import_modules[i]) == len && memcmp(k_import_modules[i], name, len) == 0)
            return (uint64_t)1 << i;
    return 0;
}

static _Thread_local struct {
    bool            on, known;
    Iron_ModuleUse *files;  /* stb_ds string map */
} g_module_uses;

void iron_module_uses_note(bool on) {
    shfree(g_module_uses.files);
    g_module_uses.files = NULL;
    g_module_uses.known = false;
    g_module_uses.on = on;
}

bool iron_module_uses(const Iron_ModuleUse **files, int *count) {
    *files = g_module_uses.files;
    *count = (int)shlen(g_module_uses.files);
    return g_module_uses.known;
}

static void use_import(ImportUses *uses, const Iron_Symbol *sym) {
    if (!sym || !sym->decl_node || !in_prelude(sym->span.filename)) return;
    const char *module = prelude_file_module(sym->span.filename);
    if (module) uses->used |= iron_module_bit(module, strlen(module));
}

static void use_type(ImportUses *uses, const char *name) {
    if (name) use_import(uses, iron_scope_lookup(uses->global, name));
}

static bool visit_import_use(Iron_Visitor *v, Iron_Node *n) {
    ImportUses *uses = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: {
            Iron_Ident *id = (Iron_Ident *)n;
            use_type(uses, id->constraint_name);
            if (id->resolved_sym) use_import(uses, id->resolved_sym);
            else use_type(uses, id->name);
            break;
        }
        case IRON_NODE_ENUM_DECL: {
            /* The ordinary walk visits an enum's variants but not its
             * type parameters, whose bounds can require an import. */
            Iron_EnumDecl *e = (Iron_EnumDecl *)n;
            for (int i = 0; i < e->generic_param_count; i++)
                iron_ast_walk(e->generic_params[i], v);
            break;
        }
        case IRON_NODE_CONSTRUCT: use_type(uses, ((Iron_ConstructExpr *)n)->type_name); break;
        case IRON_NODE_ENUM_CONSTRUCT: use_type(uses, ((Iron_EnumConstruct *)n)->enum_name); break;
        case IRON_NODE_PATTERN: use_type(uses, ((Iron_Pattern *)n)->enum_name); break;
        case IRON_NODE_IS: use_type(uses, ((Iron_IsExpr *)n)->type_name); break;
        case IRON_NODE_METHOD_DECL: use_type(uses, ((Iron_MethodDecl *)n)->type_name); break;
        case IRON_NODE_OBJECT_DECL: {
            Iron_ObjectDecl *o = (Iron_ObjectDecl *)n;
            if (o->is_patch) use_type(uses, o->name);
            use_type(uses, o->extends_name);
            for (int i = 0; i < o->implements_count; i++) use_type(uses, o->implements_names[i]);
            break;
        }
        /* These type arguments and nested annotations are not children
         * in the ordinary expression walk. */
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
            for (int i = 0; i < m->generic_arg_count; i++) iron_ast_walk(m->generic_args[i], v);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *x = (Iron_IndexExpr *)n;
            for (int i = 1; i < x->type_arg_count; i++) iron_ast_walk(x->type_args[i], v);
            break;
        }
        case IRON_NODE_TYPE_ANNOTATION: {
            Iron_TypeAnnotation *a = (Iron_TypeAnnotation *)n;
            use_type(uses, a->name);
            for (int i = 0; i < a->tuple_elem_count; i++) iron_ast_walk(a->tuple_elems[i], v);
            for (int i = 0; i < a->func_param_count; i++) iron_ast_walk(a->func_params[i], v);
            iron_ast_walk(a->func_return, v);
            iron_ast_walk(a->pointer_pointee, v);
            iron_ast_walk(a->weak_rc_inner, v);
            iron_ast_walk(a->rc_inner, v);
            iron_ast_walk(a->array_elem_ann, v);
            break;
        }
        default: break;
    }
    return true;
}

/* The modules the package names; noted for each file when that is asked. */
static uint64_t modules_used(ResolveCtx *ctx, Iron_Program *program) {
    ImportUses uses = { .global = ctx->global_scope };
    Iron_Visitor visitor = { .ctx = &uses, .visit_node = visit_import_use };
    uint64_t all = 0;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *user = program->decls[i];
        if (!user || in_prelude(user->span.filename)) continue;
        uses.used = 0;
        iron_ast_walk(user, &visitor);
        all |= uses.used;
        if (!g_module_uses.on || !user->span.filename || !uses.used) continue;
        if (!g_module_uses.files) sh_new_strdup(g_module_uses.files);
        uint64_t before = shget(g_module_uses.files, user->span.filename);
        shput(g_module_uses.files, user->span.filename, before | uses.used);
    }
    g_module_uses.known = g_module_uses.on;
    return all;
}

static void warn_unused_imports(ResolveCtx *ctx, Iron_Program *program) {
    iron_module_uses_note(g_module_uses.on);
    if (ctx->diags->error_count || iron_stdlib_origin_classify(NULL) < 0) return;
    bool scanned = g_module_uses.on;
    uint64_t used = scanned ? modules_used(ctx, program) : 0;
    /* A slice does not have every file: check_ifaces.c asks what the others
     * use, and has the whole program checked when no file uses an import. */
    if (iron_origin_in_slice()) return;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_IMPORT_DECL || iron_stdlib_origin_classify(d->span.filename) != 0)
            continue;
        Iron_ImportDecl *imp = (Iron_ImportDecl *)d;
        if (!imp->path || imp->alias) continue;
        /* A local import documents a dependency. Only these standard
         * modules require an import to make their declarations visible. */
        uint64_t module = iron_module_bit(imp->path, strlen(imp->path));
        if (!module) continue;
        if (!scanned) used = modules_used(ctx, program);
        scanned = true;
        if (used & module) continue;
        char msg[128];
        snprintf(msg, sizeof(msg), "unused import '%s'", imp->path);
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_WARNING, IRON_WARN_UNUSED_IMPORT,
                       iron_span_merge(imp->span, imp->path_span), msg, "remove this import");
    }
}

/* Does a file of the program (any file of the package: an import is per
 * package, manual 5.9) import `module`? The library's own imports do not
 * count: websocket.iron imports http for itself. */
static bool program_imports(const Iron_Program *program, const char *module) {
    for (int i = 0; i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_IMPORT_DECL || in_prelude(d->span.filename)) continue;
        const char *path = ((const Iron_ImportDecl *)d)->path;
        if (path && strcmp(path, module) == 0) return true;
    }
    return false;
}

bool iron_stdlib_file_unimported(const Iron_Program *program, const char *file) {
    if (!program || !file || iron_stdlib_origin_classify(NULL) < 0 || !in_prelude(file))
        return false;
    const char *module = prelude_file_module(file);
    return module && !program_imports(program, module);
}

/* The program sees the prelude, but the prelude does not import the
 * program. Share symbols (including their eventual types), not the map.
 * Keep the combined root for duplicate detection and later passes. */
static void collect_prelude_scope(ResolveCtx *ctx, Iron_Scope *global, Iron_Arena *arena) {
    if (iron_stdlib_origin_classify(NULL) < 0) return;
    Iron_Scope *prelude = iron_scope_create(arena, NULL, IRON_SCOPE_GLOBAL);
    if (!prelude) iron_oom_abort("prelude scope");
    /* A module that is in the prelude only because another one depends on
     * it (http under `import websocket`) stays the library's: the program
     * names its declarations only after importing it by name. */
    const char *last_file = NULL;
    bool last_unimported = false;
    for (ptrdiff_t i = 0; i < shlen(global->symbols); i++) {
        Iron_Symbol *sym = global->symbols[i].value;
        if (!sym->decl_node || in_prelude(sym->span.filename))
            iron_scope_define(prelude, arena, sym);
        if (!sym->decl_node) continue;
        if (sym->span.filename != last_file) {
            last_file = sym->span.filename;
            last_unimported = iron_stdlib_file_unimported(ctx->program, last_file);
        }
        sym->is_unimported = last_unimported;
    }
    global->stdlib_scope = prelude;
}

/* The source text of the type arguments an instance was made with, or NULL
 * for a declaration that is no instance. */
static const char *const *instance_arguments(const Iron_Node *decl, int *count) {
    *count = 0;
    if (!decl) return NULL;
    if (decl->kind == IRON_NODE_FUNC_DECL)
        return iron_generics_argument_texts(((const Iron_FuncDecl *)decl)->name, count);
    if (decl->kind == IRON_NODE_OBJECT_DECL)
        return iron_generics_argument_texts(((const Iron_ObjectDecl *)decl)->name, count);
    if (decl->kind != IRON_NODE_METHOD_DECL) return NULL;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    const char *const *args = iron_generics_argument_texts(md->method_name, count);
    return args ? args : iron_generics_argument_texts(md->type_name, count);
}

/* Is `name` a type the enclosing instance was given? `T.f()` and `g[T]()`
 * in a template then name it because the caller wrote it, whose file sees
 * it: the template's file does not have to. */
static bool names_type_argument(ResolveCtx *ctx, const char *name) {
    int count = 0;
    const char *const *args = instance_arguments(ctx->body_decl, &count);
    size_t len = name ? strlen(name) : 0;
    if (len == 0) return false;
    for (int i = 0; args && i < count; i++) {
        for (const char *at = args[i]; (at = strstr(at, name)); at += len) {
            char before = at > args[i] ? at[-1] : ' ', after = at[len];
            if (!isalnum((unsigned char)before) && before != '_' &&
                !isalnum((unsigned char)after) && after != '_')
                return true;
        }
    }
    return false;
}

static void define_type_name(Iron_Scope *scope, Iron_Scope *global, const char *name,
                             Iron_Arena *arena) {
    Iron_Symbol *s = name ? iron_scope_lookup(global, name) : NULL;
    if (s && (s->sym_kind == IRON_SYM_TYPE || s->sym_kind == IRON_SYM_ENUM ||
              s->sym_kind == IRON_SYM_INTERFACE))
        iron_scope_define(scope, arena, s);
}

/* Defines the types that the annotation `n` names, and adds the objects
 * among them that were new to `left`. */
static void define_named_types(Iron_Scope *scope, Iron_Scope *global, Iron_Node *n,
                               Iron_ObjectDecl ***left, Iron_Arena *arena) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION) return;
    Iron_TypeAnnotation *a = (Iron_TypeAnnotation *)n;
    if (a->name && !iron_scope_lookup(scope, a->name)) {
        define_type_name(scope, global, a->name, arena);
        Iron_Symbol *s = iron_scope_lookup(scope, a->name);
        if (s && s->decl_node && s->decl_node->kind == IRON_NODE_OBJECT_DECL)
            arrput(*left, (Iron_ObjectDecl *)s->decl_node);
    }
    for (int i = 0; i < a->generic_arg_count; i++)
        define_named_types(scope, global, a->generic_args[i], left, arena);
    for (int i = 0; i < a->func_param_count; i++)
        define_named_types(scope, global, a->func_params[i], left, arena);
    for (int i = 0; i < a->tuple_elem_count; i++)
        define_named_types(scope, global, a->tuple_elems[i], left, arena);
    define_named_types(scope, global, a->func_return, left, arena);
    define_named_types(scope, global, a->pointer_pointee, left, arena);
    define_named_types(scope, global, a->weak_rc_inner, left, arena);
    define_named_types(scope, global, a->rc_inner, left, arena);
    define_named_types(scope, global, a->array_elem_ann, left, arena);
}

/* The types of the fields of `od`, and of theirs: Fields[Self]() starts
 * from a value of each. */
static void define_field_types(Iron_Scope *scope, Iron_Scope *global, Iron_ObjectDecl *od,
                               Iron_Arena *arena) {
    Iron_ObjectDecl **left = NULL;
    arrput(left, od);
    while (arrlen(left) > 0) {
        Iron_ObjectDecl *next = arrpop(left);
        for (int i = 0; i < next->field_count; i++) {
            Iron_Field *f = (Iron_Field *)next->fields[i];
            if (f) define_named_types(scope, global, f->type_ann, &left, arena);
        }
    }
    arrfree(left);
}

/* Instantiation writes concrete type names into a template. Give the
 * instance just those types (also in compound arguments), and give a
 * copied interface default its receiver and the types of the receiver's
 * fields, which a reflection loop writes into it. Neither imports caller
 * values. */
Iron_Scope *iron_decl_scope(Iron_Scope *global, const Iron_Node *decl, Iron_Arena *arena) {
    if (!global || !global->stdlib_scope || !decl || !in_prelude(decl->span.filename))
        return global;
    int count = 0;
    const char *const *args = instance_arguments(decl, &count);
    Iron_Symbol *owner = NULL;
    if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        if (md->is_iface_default && !iron_scope_lookup(global->stdlib_scope, md->type_name))
            owner = iron_scope_lookup(global, md->type_name);
    }
    if (!args && !owner) return global->stdlib_scope;
    Iron_Scope *scope = iron_scope_create(arena, global->stdlib_scope, IRON_SCOPE_BLOCK);
    if (!scope) iron_oom_abort("stdlib instance scope");
    if (owner) {
        iron_scope_define(scope, arena, owner);
        if (owner->decl_node && owner->decl_node->kind == IRON_NODE_OBJECT_DECL) {
            define_field_types(scope, global, (Iron_ObjectDecl *)owner->decl_node, arena);
        }
    }
    Iron_DiagList scratch = iron_diaglist_create();
    for (int i = 0; i < count; i++) {
        Iron_Lexer lexer = iron_lexer_create(args[i], decl->span.filename, arena, &scratch);
        Iron_Token *tokens = iron_lex_all(&lexer);
        for (ptrdiff_t j = 0; j < arrlen(tokens); j++)
            if (tokens[j].kind == IRON_TOK_IDENTIFIER)
                define_type_name(scope, global, tokens[j].value, arena);
        arrfree(tokens);
    }
    iron_diaglist_free(&scratch);
    return scope;
}

/* Bind names for the symbolic task summary after materialization. Type-dependent
 * names in a template are diagnosed when its concrete instance is resolved. */
void iron_resolve_template_bindings(Iron_Node *decl, Iron_Scope *scope, Iron_Arena *arena) {
    scope = iron_decl_scope(scope, decl, arena);
    Iron_DiagList deferred = iron_diaglist_create();
    ResolveCtx ctx = { .arena = arena, .diags = &deferred, .global_scope = scope,
                       .current_scope = scope };
    resolve_node(&ctx, decl);
    iron_diaglist_free(&deferred);
}

Iron_Scope *iron_resolve(Iron_Program *program, Iron_Arena *arena,
                          Iron_DiagList *diags,
                          const _Atomic bool *cancel_flag) {
    if (!program) return NULL;
    /* HARD-05: pre-entry cancel check. */
    if (iron_cancel_requested(cancel_flag)) return NULL;

    ResolveCtx ctx;

    memset(&ctx, 0, sizeof(ctx));
    ctx.arena              = arena;
    ctx.program            = program;
    ctx.diags              = diags;
    ctx.global_scope       = iron_scope_create(arena, NULL, IRON_SCOPE_GLOBAL);
    /* HARD-09 CR-03: if the top-level arena allocation fails we cannot
     * proceed with resolution. Emit a meta-diagnostic and return NULL so
     * the caller can surface it without aborting the process. */
    if (!ctx.global_scope) {
        Iron_Span empty_span = {0};
        iron_diag_emit(diags, arena, IRON_DIAG_ERROR,
                       IRON_ERR_LEXER_OOM, empty_span,
                       "out of memory while creating global scope", NULL);
        return NULL;
    }
    ctx.current_scope      = ctx.global_scope;
    ctx.current_method     = NULL;
    ctx.current_type_name  = NULL;
    ctx.cancel_flag        = cancel_flag;
    ctx.skipped_scope_pushes = 0;
    ctx.in_error_recovery  = false;
    /* Initialize cross-module check state. The carve-out line is read
     * from Iron_Program (which copies it from Iron_Parser at parse
     * exit). build.c / check.c populate the parser value after stdlib
     * prepends; user code without prepends has user_source_start_line
     * == 0, which keeps the gate inert (no real line satisfies
     * line < 0). */
    ctx.emitted_first_e0320    = false;
    ctx.user_source_start_line = program->user_source_start_line;
    /* Phase 17 VAL-01: cleared by default; set true only inside the
     * IRON_NODE_ASSIGN case while walking a bare-IDENT LHS. */
    ctx.is_assign_lhs          = false;
    ctx.in_match_pattern       = false;

    /* Initialize type system */
    iron_types_init(arena);

    /* FIX-03 / AUDIT-04 §4: SAFETY — the builtin symbol registration block
     * below (lines ~849-~1010, print/println/len/min/max/clamp/abs/assert/
     * range/...) allocates each Iron_Symbol via iron_symbol_create on the
     * compilation arena, then stores it in ctx.global_scope->symbols (the
     * stb_ds shmap covered by §3). The stb_ds shmap holds pointers whose
     * BACKING storage is the compilation arena; when the arena is freed,
     * the shmap's key bytes (duplicated by sh_new_strdup at scope.c:17)
     * remain heap-owned and leak to process exit. The VALUES (Iron_Symbol*)
     * are arena-owned and reclaimed at arena teardown. No dangling-pointer
     * risk: shmap readers always run before arena teardown (resolve and
     * typecheck share the same ctx lifetime). Same cross-arena coupling as
     * §3; same tradeoff justification. */
    /* Register built-in functions in global scope.
     * print/println map to printf in codegen; register as func(String)->Void
     * so the resolver and type-checker accept them without errors.
     * Using a single-String-param signature works for all current test fixtures. */
    {
        Iron_Type *str_t  = iron_type_make_primitive(IRON_TYPE_STRING);
        Iron_Type *void_t = iron_type_make_primitive(IRON_TYPE_VOID);
        Iron_Type *params[1];
        params[0] = str_t;
        Iron_Type *println_type = iron_type_make_func(arena, params, 1, void_t);

        static const char *print_builtins[] = { "print", "println" };
        for (int bi = 0; bi < 2; bi++) {
            Iron_Span no_span = {0};
            Iron_Symbol *bsym = iron_symbol_create(arena, print_builtins[bi],
                                                    IRON_SYM_FUNCTION,
                                                    NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (!bsym) { ctx.in_error_recovery = true; continue; }
            bsym->type = println_type;
            iron_scope_define(ctx.global_scope, arena, bsym);
        }
    }

    /* Register remaining builtins: len(String)->Int, min/max(Int,Int)->Int,
     * clamp(Int,Int,Int)->Int, abs(Int)->Int, assert(Bool, String?)->Void.
     * These are handled by the codegen but must be in scope so the resolver
     * and type-checker accept call sites without emitting undefined-identifier
     * errors.  Signatures use Int/String for simplicity; the type-checker
     * only verifies that a matching IRON_SYM_FUNCTION symbol exists. */
    {
        Iron_Span no_span = {0};
        Iron_Type *int_t   = iron_type_make_primitive(IRON_TYPE_INT);
        Iron_Type *str_t   = iron_type_make_primitive(IRON_TYPE_STRING);
        Iron_Type *bool_t  = iron_type_make_primitive(IRON_TYPE_BOOL);
        Iron_Type *void_t  = iron_type_make_primitive(IRON_TYPE_VOID);

        /* len(String) -> Int */
        {
            Iron_Type *params[1] = { str_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 1, int_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "len",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) {
                sym->type = fn;
                iron_scope_define(ctx.global_scope, arena, sym);
            } else {
                ctx.in_error_recovery = true;
            }
        }
        /* min(Int, Int) -> Int */
        {
            Iron_Type *params[2] = { int_t, int_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 2, int_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "min",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* max(Int, Int) -> Int */
        {
            Iron_Type *params[2] = { int_t, int_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 2, int_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "max",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* clamp(Int, Int, Int) -> Int */
        {
            Iron_Type *params[3] = { int_t, int_t, int_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 3, int_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "clamp",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* abs(Int) -> Int */
        {
            Iron_Type *params[1] = { int_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 1, int_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "abs",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* range(Int) -> Int */
        {
            Iron_Type *params[1] = { int_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 1, int_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "range",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* assert(Bool, String) -> Void. The message is optional at call
         * sites: typecheck accepts assert(cond) and lowering supplies the
         * source location as the message (the runtime takes both). */
        {
            Iron_Type *params[2] = { bool_t, str_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 2, void_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "assert",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* read_file(String) -> String — comptime only */
        {
            Iron_Type *params[1] = { str_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 1, str_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "read_file",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
        /* fill(Int, Int) -> [Int]  (type checker special-cases to infer [T]) */
        {
            Iron_Type *arr_t = iron_type_make_array(arena, int_t, -1, false);
            Iron_Type *params[2] = { int_t, int_t };
            Iron_Type *fn = iron_type_make_func(arena, params, 2, arr_t);
            Iron_Symbol *sym = iron_symbol_create(arena, "fill",
                                                   IRON_SYM_FUNCTION, NULL, no_span);
            /* HARD-09 CR-03: skip builtin on arena OOM. */
            if (sym) { sym->type = fn; iron_scope_define(ctx.global_scope, arena, sym); }
            else     { ctx.in_error_recovery = true; }
        }
    }

    /* Register primitive type names (Int, Float, Bool, etc.) as IRON_SYM_TYPE
     * so that Float(x), Int(x), Bool(x) casts resolve during name resolution.
     * Each symbol's type is the corresponding primitive type singleton. */
    {
        Iron_Span no_span = {0};
        static const struct { const char *name; Iron_TypeKind kind; } prims[] = {
            { "Int",     IRON_TYPE_INT     },
            { "Int8",    IRON_TYPE_INT8    },
            { "Int16",   IRON_TYPE_INT16   },
            { "Int32",   IRON_TYPE_INT32   },
            { "Int64",   IRON_TYPE_INT64   },
            { "UInt",    IRON_TYPE_UINT    },
            { "UInt8",   IRON_TYPE_UINT8   },
            { "UInt16",  IRON_TYPE_UINT16  },
            { "UInt32",  IRON_TYPE_UINT32  },
            { "UInt64",  IRON_TYPE_UINT64  },
            { "Float",   IRON_TYPE_FLOAT   },
            { "Float32", IRON_TYPE_FLOAT32 },
            { "Float64", IRON_TYPE_FLOAT64 },
            { "Bool",    IRON_TYPE_BOOL    },
            { "String",  IRON_TYPE_STRING  },
        };
        for (int pi = 0; pi < (int)(sizeof(prims)/sizeof(prims[0])); pi++) {
            Iron_Type *pt = iron_type_make_primitive(prims[pi].kind);
            Iron_Symbol *sym = iron_symbol_create(arena, prims[pi].name,
                                                   IRON_SYM_TYPE, NULL, no_span);
            /* HARD-09 CR-03: skip primitive type registration on arena OOM. */
            if (!sym) { ctx.in_error_recovery = true; continue; }
            sym->type = pt;
            iron_scope_define(ctx.global_scope, arena, sym);
        }
    }

    /* Pass 1a: Collect all top-level declarations into global scope */
    for (int i = 0; i < program->decl_count; i++) {
        if (program->decls[i]) {
            collect_decl(&ctx, program->decls[i]);
        }
    }

    /* Pass 1b: Attach methods to their owning types */
    for (int i = 0; i < program->decl_count; i++) {
        if (program->decls[i]) {
            attach_method(&ctx, program->decls[i]);
        }
    }

    /* Pass 2: Resolve identifiers in all declaration bodies */
    Iron_Scope *global = ctx.global_scope;
    collect_prelude_scope(&ctx, global, arena);
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        ctx.current_scope = ctx.global_scope = iron_decl_scope(global, decl, arena);

        switch ((int)(decl->kind)) {
            case IRON_NODE_FUNC_DECL:
            case IRON_NODE_METHOD_DECL:
                ctx.body_file = decl->span.filename;
                ctx.body_span = decl->span;
                ctx.body_decl = decl;
                resolve_node(&ctx, decl);
                ctx.body_file = NULL;
                ctx.body_decl = NULL;
                break;
            case IRON_NODE_OBJECT_DECL:
            case IRON_NODE_INTERFACE_DECL:
            case IRON_NODE_ENUM_DECL:
            case IRON_NODE_IMPORT_DECL:
                /* Bodies of these are handled during type checking passes */
                break;
            /* -Wswitch-enum opt-out: Pass 2 runs over top-level declarations;
             * any stray expression/statement kinds reach the default and go
             * through the generic resolve_node path. */
            default:
                resolve_node(&ctx, decl);
                break;
        }
    }

    ctx.current_scope = ctx.global_scope = global;
    order_global_inits(program);

    validate_imports(&ctx, program);
    warn_unused_imports(&ctx, program);

    iron_method_index_free(ctx.methods);
    iron_object_index_free(ctx.objects);
    return ctx.global_scope;
}
