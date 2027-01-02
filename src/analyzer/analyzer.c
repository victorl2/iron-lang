#include "analyzer/analyzer.h"
#include "analyzer/check_reuse.h"
#include <string.h>
#include "analyzer/resolve.h"
#include "analyzer/typecheck.h"
#include "analyzer/capture.h"
#include "analyzer/thread_safety.h"
#include "analyzer/iface_defaults.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/generics.h"
#include "analyzer/expand.h"
#include "analyzer/init_check.h"
#include "analyzer/take_check.h"
#include "analyzer/must_end.h"
#include "analyzer/global_order.h"
#include "analyzer/library.h"
#include "analyzer/list_ownership.h"
#include "analyzer/view_check.h"
#include "analyzer/borrow.h"
#include "analyzer/effects.h"
#include "analyzer/unused_var.h"
#include "analyzer/unread_result.h"
#include "analyzer/match_value.h"
#include "analyzer/escape.h"
#include "analyzer/concurrency.h"
#include "analyzer/guard_rules.h"
#include "analyzer/web_await_check.h"
#include "analyzer/web_top_level_loader_check.h"
#include "analyzer/scope.h"
#include "comptime/comptime.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "parser/parser.h"
#include "vendor/stb_ds.h"
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

/* Mark functions that need a generation counter for addressed stack storage. */
typedef struct {
    bool found;
} MarkLocalAddrCtx;

static bool mlaa_sym_is_stack_local(const Iron_Symbol *sym) {
    if (!sym) return false;
    if (sym->sym_kind == IRON_SYM_PARAM) return true;
    if (sym->sym_kind != IRON_SYM_VARIABLE) return false;
    /* Mirrors typecheck.c::sym_is_stack_local conservative semantics:
     * any IRON_SYM_VARIABLE counts as a stack-local for PTR-10 purposes
     * (top-level globals are excluded from `&` syntax in this phase
     * regardless). The runtime panic remains the safety net for any
     * dynamic dispatch we can't see at compile time. */
    return true;
}

static bool mlaa_visit(Iron_Visitor *v, Iron_Node *n) {
    MarkLocalAddrCtx *ctx = (MarkLocalAddrCtx *)v->ctx;
    if (ctx->found) return false;  /* short-circuit on first hit */
    if (!n) return true;

    /* Case A: explicit & operator on a stack-local. */
    if (n->kind == IRON_NODE_UNARY) {
        Iron_UnaryExpr *ue = (Iron_UnaryExpr *)n;
        if ((int)ue->op == (int)IRON_OP_IMPLICIT_ADDRESS) {
            Iron_Symbol *root = iron_walk_to_root_binding(ue->operand);
            if (mlaa_sym_is_stack_local(root)) {
                ctx->found = true;
                return false;
            }
        }
    }

    return true;
}

static bool mark_one_body(Iron_Node *body) {
    if (!body) return false;
    MarkLocalAddrCtx ctx = { .found = false };
    Iron_Visitor v = { .ctx = &ctx, .visit_node = mlaa_visit, .post_visit = NULL };
    iron_ast_walk(body, &v);
    return ctx.found;
}

static void mark_takes_local_addr_pass(Iron_Program *program) {
    if (!program) return;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
            fd->takes_local_addr = mark_one_body(fd->body);
        } else if (d->kind == IRON_NODE_METHOD_DECL) {
            /* Methods (in-object and patch) are flattened to top-level
             * Iron_MethodDecl nodes by the parser's `extra_decls_out`
             * mechanism. The walker visits each method body directly. */
            Iron_MethodDecl *md = (Iron_MethodDecl *)d;
            md->takes_local_addr = mark_one_body(md->body);
        }
    }
}

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
/* CONTEXT.md lock: NULL flag means never cancel; relaxed ordering ok. */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* HARD-02 / HARD-03 / HARD-05: mode-aware, cancel-aware analyzer dispatcher.
 * Every pass runs unconditionally on the AST (no short-circuits on
 * diags->error_count). Passes are responsible for tolerating ErrorNode and
 * partial annotations (HARD-04). The one remaining `error_count == 0` guard
 * is the comptime stage (Step 6) — running comptime on a broken AST is
 * unsafe, so we preserve that semantic gate.
 *
 * cancel_flag is threaded into every pass; on observation each pass exits
 * early with partial annotations intact. Between-pass safepoint polls in
 * this dispatcher give O(1)-bounded cancel observation across passes. */

static void merge_patch_conformance(Iron_Program *program, Iron_Arena *arena) {
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *pd = program->decls[i];
        if (!pd || pd->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *patch = (Iron_ObjectDecl *)pd;
        if (!patch->is_patch || patch->implements_count == 0 ||
            !patch->target_type_name) continue;
        Iron_ObjectDecl *target = NULL;
        for (int j = 0; j < program->decl_count; j++) {
            Iron_Node *td = program->decls[j];
            if (!td || td->kind != IRON_NODE_OBJECT_DECL) continue;
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)td;
            if (!od->is_patch && od->name &&
                strcmp(od->name, patch->target_type_name) == 0) {
                target = od;
                break;
            }
        }
        if (!target) continue;
        for (int k = 0; k < patch->implements_count; k++) {
            const char *nm = patch->implements_names[k];
            bool have = false;
            for (int t = 0; t < target->implements_count; t++)
                if (strcmp(target->implements_names[t], nm) == 0) { have = true; break; }
            if (!have) {
                IRON_ARENA_ARR_PUSH(arena, target->implements_names,
                                    target->implements_count, nm);
                target->implements_count++;
            }
        }
        patch->patch_implements_count = patch->implements_count;
        patch->implements_count = 0;
    }
}

static Iron_AnalyzeResult analyze_late_passes(Iron_Program *program,
                                              IronAnalysisMode mode,
                                              Iron_Arena *arena,
                                              Iron_DiagList *diags,
                                              const char *source_file_dir,
                                              const char *source_text, size_t source_len,
                                              bool force_comptime,
                                              IronBuildTarget target,
                                              const _Atomic bool *cancel_flag,
                                              Iron_AnalyzeResult result);

/* The analysis whose generic instances and interface answers this thread
 * holds: a byte of its arena, compared and never read. Both tables point
 * into that arena, so they live as long as it does and are released when
 * it is freed (#1526). An arena freed on another thread, or after a later
 * analysis started on this one, finds another token and leaves the state
 * alone: its owner releases it at its next analysis or with
 * iron_analysis_thread_release(). */
static _Thread_local const void *g_analysis_token;

static _Thread_local bool g_diagnostics_only;

void iron_analysis_set_diagnostics_only(bool on) { g_diagnostics_only = on; }
bool iron_analysis_diagnostics_only(void) { return g_diagnostics_only; }

static void analysis_state_release(void *token) {
    if (g_analysis_token != token) return;
    g_analysis_token = NULL;
    iron_generics_reset();
    iron_type_set_program(NULL);
}

void iron_analysis_thread_release(void) {
    g_analysis_token = NULL;
    iron_generics_reset();
    iron_type_set_program(NULL);
}

static Iron_AnalyzeResult analyze_with_mode(Iron_Program *program,
                                            IronAnalysisMode mode,
                                            Iron_Arena *arena,
                                            Iron_DiagList *diags,
                                            const char *source_file_dir,
                                            const char *source_text, size_t source_len,
                                            bool force_comptime,
                                            IronBuildTarget target,
                                            const _Atomic bool *cancel_flag);

/* Adds to `kept` the diagnostics of `from` that it does not have yet: what
 * could not be expanded is reported again in every round. */
static void keep_new_diags(Iron_DiagList *kept, const Iron_DiagList *from, Iron_Arena *arena) {
    for (int i = 0; i < from->count; i++) {
        const Iron_Diagnostic *d = &from->items[i];
        bool known = false;
        for (int k = 0; !known && k < kept->count; k++) {
            const Iron_Diagnostic *o = &kept->items[k];
            known = o->code == d->code && o->span.line == d->span.line &&
                    o->span.col == d->span.col && o->message && d->message &&
                    strcmp(o->message, d->message) == 0 &&
                    (o->span.filename == d->span.filename ||
                     (o->span.filename && d->span.filename &&
                      strcmp(o->span.filename, d->span.filename) == 0)) &&
                    (o->suggestion == d->suggestion ||
                     (o->suggestion && d->suggestion && strcmp(o->suggestion, d->suggestion) == 0));
        }
        if (!known)
            iron_diag_emit(kept, arena, d->level, d->code, d->span, d->message, d->suggestion);
    }
}

Iron_AnalyzeResult iron_analyze_with_mode(Iron_Program *program,
                                           IronAnalysisMode mode,
                                           Iron_Arena *arena,
                                           Iron_DiagList *diags,
                                           const char *source_file_dir,
                                           const char *source_text, size_t source_len,
                                           bool force_comptime,
                                           IronBuildTarget target,
                                           const _Atomic bool *cancel_flag) {
    int first = diags->count;
    Iron_AnalyzeResult result = analyze_with_mode(program, mode, arena, diags, source_file_dir,
                                                  source_text, source_len, force_comptime,
                                                  target, cancel_flag);
    /* A message never names the hidden binding of a value match. */
    iron_match_value_present(diags, arena, first);
    return result;
}

/* Keep check and build in agreement with the web link in build_web.c.
 * Diagnose the import the program wrote, not the imports of the module
 * itself (websocket brings in net and http). */
static void check_web_imports(const Iron_Program *program, Iron_Arena *arena,
                              Iron_DiagList *diags) {
    static const char *const unavailable[] = {
        "compress", "crypto", "http", "ml", "mysql", "net", "regex", "websocket", NULL
    };
    for (int i = 0; i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_IMPORT_DECL) continue;
        if (iron_stdlib_origin_classify(d->span.filename) == 1 &&
            !iron_origin_is_library_stub(d->span.filename)) continue;
        const char *path = ((const Iron_ImportDecl *)d)->path;
        for (int j = 0; path && unavailable[j]; j++) {
            if (strcmp(path, unavailable[j]) != 0) continue;
            char message[128];
            snprintf(message, sizeof(message),
                     "the %s module is not available for the web target", path);
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_IMPORT_NOT_FOUND,
                           d->span, message, NULL);
            break;
        }
    }
}

static Iron_AnalyzeResult analyze_with_mode(Iron_Program *program,
                                            IronAnalysisMode mode,
                                            Iron_Arena *arena,
                                            Iron_DiagList *diags,
                                            const char *source_file_dir,
                                            const char *source_text, size_t source_len,
                                            bool force_comptime,
                                            IronBuildTarget target,
                                            const _Atomic bool *cancel_flag) {
    Iron_AnalyzeResult result = { .global_scope = NULL, .has_errors = false,
                                   .program = program };

    /* Step 1: Initialize type system (interned primitives) */
    iron_types_init(arena);

    /* HARD-05: between-pass cancel safepoint. */
    if (iron_cancel_requested(cancel_flag)) { result.has_errors = (diags->error_count > 0); return result; }

    /* Step 1a: `patch object T impl I` declares that T conforms to I. Move
     * the conformance onto T's own declaration so every pass that reads
     * implements (assignability, the interface registry, default bodies)
     * sees it; it used to be parsed and then ignored. Patches of builtin
     * types have no object declaration and keep theirs. */
    iron_reject_library_redeclarations(program, arena, diags);
    iron_check_private_type_names(program, arena, diags);
    merge_patch_conformance(program, arena);

    /* Step 1b: interface default bodies — monomorphise each defaulted
     * interface method into every implementor that does not define it, so
     * the resolver and every later pass see an ordinary patch method. */
    iron_iface_synthesize_defaults(program, arena, diags);
    iron_stdlib_elide_unreached(program, arena);
    if (iron_cancel_requested(cancel_flag)) { result.has_errors = (diags->error_count > 0); return result; }

    /* Steps 2-3: name resolution and type checking, repeated while type
     * checking requests new generic instances: each round's instances are
     * cloned into the program and the round is redone (its diagnostics
     * discarded) so the instances are resolved and checked like the rest.
     * Programs without user generics run exactly one round. */
    iron_generics_reset();
    /* Which objects implement an interface decides whether its values can
     * be copied (#1341). */
    iron_type_set_program(program);
    {
        void *token = iron_arena_alloc(arena, 1, 1);
        if (!token || !iron_arena_on_free(arena, analysis_state_release, token))
            iron_oom_abort("analysis state");
        g_analysis_token = token;
    }
    int diag_mark = diags->count;
    /* What iron_match_value_lower reports, kept apart: each declaration is
     * lowered once, and a later round drops the diagnostics of the one
     * before. */
    Iron_DiagList match_diags = iron_diaglist_create();
    /* The same for what the expansion of reflection reports: a loop or a
     * `comptime error` is expanded once and gone in the next round, which
     * dropped its error whenever the round had made another instance. */
    Iron_DiagList reflect_diags = iron_diaglist_create();
    for (int round = 0; ; round++) {
        /* Reflection is source expansion. Run it before each resolve round so
         * newly materialised generic instances are expanded with concrete
         * type arguments, while generic templates remain intact. */
        Iron_DiagList expanded = iron_diaglist_create();
        iron_expand_reflection(program, arena, &expanded);
        keep_new_diags(&reflect_diags, &expanded, arena);
        iron_diaglist_free(&expanded);
        iron_match_value_flush(&reflect_diags, diags, arena);
        /* A match that gives a value becomes the statement match it stands
         * for (manual 4.7.1): after the expansion, which prints a loop body
         * and parses it again, and for the instances the round before
         * added. */
        iron_match_value_lower(program, arena, &match_diags);
        /* Step 2: Name resolution */
        result.global_scope = iron_resolve(program, arena, diags, cancel_flag);

        if (iron_cancel_requested(cancel_flag)) {
            iron_diaglist_free(&match_diags);
            iron_diaglist_free(&reflect_diags);
            result.has_errors = (diags->error_count > 0);
            return result;
        }

        /* Step 3: Type checking — runs regardless of resolve errors (HARD-03) */
        program->thread_checks = NULL;
        program->thread_sites = NULL;
        program->thread_site_count = 0;
        iron_typecheck(program, result.global_scope, arena, diags, cancel_flag);

        if (round >= 16) {   /* runaway recursive instantiation */
            program->texts = NULL;
            break;
        }
        int before = diags->count;
        if (iron_generics_materialize(program, arena, diags) == 0) break;
        /* A clone that fails to parse keeps its errors; otherwise redo. */
        if (diags->count != before) {
            program->texts = NULL;
            break;
        }
        iron_diaglist_truncate(diags, diag_mark);
    }
    iron_match_value_flush(&match_diags, diags, arena);
    iron_diaglist_free(&match_diags);
    iron_diaglist_free(&reflect_diags);
    iron_check_library_interface(arena, diags);
    /* Later passes and lowering see only instances. The LSP keeps the
     * templates for navigation and hover, but runs the later passes on the
     * instances alone too: on a template body they report what ironc check
     * does not (a `var` set used through a mutating method is "never
     * reassigned" when the method was never resolved on the template). */
    if (mode != IRON_ANALYSIS_MODE_LSP) {
        iron_generics_drop_templates(program, result.global_scope, arena);
        return analyze_late_passes(program, mode, arena, diags, source_file_dir,
                                   source_text, source_len, force_comptime,
                                   target, cancel_flag, result);
    }
    int all_n = program->decl_count;
    Iron_Node **all = NULL;
    if (all_n > 0) {
        all = (Iron_Node **)iron_arena_alloc(arena, sizeof(Iron_Node *) * (size_t)all_n,
                                             _Alignof(Iron_Node *));
        if (all) memcpy(all, program->decls, sizeof(Iron_Node *) * (size_t)all_n);
    }
    if (all) iron_generics_drop_templates(program, result.global_scope, arena);
    result = analyze_late_passes(program, mode, arena, diags, source_file_dir,
                                 source_text, source_len, force_comptime, target,
                                 cancel_flag, result);
    if (all) {
        /* The later passes add and remove no declarations: put the
         * templates back where they were. */
        arrsetlen(program->decls, all_n);
        memcpy(program->decls, all, sizeof(Iron_Node *) * (size_t)all_n);
        program->decl_count = all_n;
    }
    return result;
}

/* ── One form of a method call ───────────────────────────────────────────── */

/* `T.m(x, a)` is the call `x.m(a)` (Iron_MethodCallExpr.receiver_is_arg). A
 * rule that read the first as it is written took `x` for the first parameter
 * and `a` for the one after it, so a view or a closure in `a` was held to
 * what the method does with another argument, or to nothing (#3635, #3639).
 * While the checks run, such a call has its receiver where every other call
 * has it, and no rule has a second form to forget. Afterwards it is again as
 * it was written, for comptime, lowering and the editor. */
typedef struct {
    Iron_MethodCallExpr *call;
    Iron_Node           *type_name;
} NamedCall;

static bool collect_named_call(Iron_Visitor *v, Iron_Node *n) {
    NamedCall **calls = (NamedCall **)v->ctx;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        if (mc->receiver_is_arg && mc->arg_count > 0) {
            NamedCall c = { mc, mc->object };
            arrput(*calls, c);
        }
    }
    return true;
}

static NamedCall *named_calls_begin(Iron_Program *program) {
    NamedCall *calls = NULL;
    Iron_Visitor v = { &calls, collect_named_call, NULL };
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++)
        if (program->decls[i]) iron_ast_walk(program->decls[i], &v);
    for (ptrdiff_t i = 0; i < arrlen(calls); i++) {
        Iron_MethodCallExpr *mc = calls[i].call;
        /* A node that two places of the tree share is turned once. */
        if (mc->object != calls[i].type_name) {
            calls[i].call = NULL;
            continue;
        }
        mc->object = mc->args[0];
        mc->args++;
        mc->arg_count--;
    }
    return calls;
}

static void named_calls_end(NamedCall *calls) {
    for (ptrdiff_t i = 0; i < arrlen(calls); i++) {
        Iron_MethodCallExpr *mc = calls[i].call;
        if (!mc) continue;
        mc->object = calls[i].type_name;
        mc->args--;
        mc->arg_count++;
    }
    arrfree(calls);
}

/* Steps 3b to 5: the checks of a typed program. Returns early when the
 * analysis is cancelled. */
static void run_checks(Iron_Program *program, IronAnalysisMode mode, Iron_Arena *arena,
                       Iron_DiagList *diags, const _Atomic bool *cancel_flag,
                       Iron_AnalyzeResult *result) {
    /* Step 3b: Capture analysis — annotate Iron_LambdaExpr.captures[] */
    iron_capture_analyze(program, result->global_scope, arena, diags, cancel_flag);

    if (iron_cancel_requested(cancel_flag)) return;

    iron_thread_check_stores(program, arena, diags);

    /* Step 3.5: Definite assignment analysis */
    iron_init_check(program, result->global_scope, arena, diags, cancel_flag);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 3.52: a binding moved by take() is not used again (#1473). */
    iron_take_check(program, arena, diags, cancel_flag);

    /* Step 3.53: a value the library wants ended by a call (a JsonStream by
     * finish()) is, on every path, and the result is used (#3332). */
    iron_must_end_check(program, arena, diags, cancel_flag);

    /* Step 3.55: lists get new owners only as fresh values (#174). */
    iron_list_ownership_check(program, arena, diags, cancel_flag);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 3.56: views never escape their block nor outlive a change of
     * their source (manual 2.15). */
    iron_view_check(program, result->global_scope, arena, diags, cancel_flag);
    iron_hint_check(program, arena, diags);
    iron_align_check(program, arena, diags);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 3.57: the borrow checker stamps every function; enforcement
     * decides which failures are errors (analyzer/borrow.h). */
    result->borrow = iron_borrow_check_cached(program, arena, diags, cancel_flag,
                                              mode == IRON_ANALYSIS_MODE_LSP);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 3.6: Phase 17 VAL-05/VAL-06 unused-var warning pass.
     * Pure read pass; no AST mutation. Safe to run unconditionally on any
     * tree the resolver has seen, including ones with prior errors.
     * Cancellation polled at per-function boundary inside the pass. */
    iron_unused_var_check(program, result->global_scope, arena, diags, cancel_flag);

    /* Step 3.7: a Result, or a task that returns one, under a name that is
     * never read (W0620, #3274). */
    iron_unread_result_check(program, arena, diags, cancel_flag);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 3c: effects through calls: the purity tiers (pure / readonly
     * methods calling free functions that perform I/O or write globals)
     * and checked capabilities (`//iron:caps`), on the borrow pass's call
     * resolution. */
    result->caps = iron_effects_check(program, result->global_scope,
                                      result->borrow, arena, diags, cancel_flag, &result->may);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 4: Escape analysis */
    iron_escape_analyze(program, result->global_scope, arena, diags, cancel_flag);

    if (iron_cancel_requested(cancel_flag)) return;

    /* Step 5: Concurrency checks */
    iron_concurrency_check(program, result->global_scope, arena, diags, cancel_flag);

    /* Lock guards: where one may be held, and a lock taken twice. */
    iron_guard_rules_check(program, arena, diags);
}

/* Steps 3a to 6: the passes after type checking, on the program's
 * instances (no generic templates). */
static Iron_AnalyzeResult analyze_late_passes(Iron_Program *program,
                                              IronAnalysisMode mode,
                                              Iron_Arena *arena,
                                              Iron_DiagList *diags,
                                              const char *source_file_dir,
                                              const char *source_text, size_t source_len,
                                              bool force_comptime,
                                              IronBuildTarget target,
                                              const _Atomic bool *cancel_flag,
                                              Iron_AnalyzeResult result) {
    if (iron_cancel_requested(cancel_flag)) { result.has_errors = (diags->error_count > 0); return result; }

    if (g_diagnostics_only) iron_check_reuse_begin(program, diags);
    iron_generics_check_values(program, arena, diags);

    /* Mark functions that take the address of local storage after type checking. */
    if (!g_diagnostics_only) mark_takes_local_addr_pass(program);

    if (iron_cancel_requested(cancel_flag)) { result.has_errors = (diags->error_count > 0); return result; }

    NamedCall *named = named_calls_begin(program);
    run_checks(program, mode, arena, diags, cancel_flag, &result);
    named_calls_end(named);

    /* What a cancelled run checked is not whole: it is not kept. */
    if (iron_cancel_requested(cancel_flag)) { result.has_errors = (diags->error_count > 0); return result; }
    iron_check_reuse_end(diags);

    if (target == IRON_TARGET_WEB) check_web_imports(program, arena, diags);

    /* Step 5.5: Web target `await` reachability check (WEB-RUNTIME-04).
     * Runs only when target == IRON_TARGET_WEB. No-op on native.
     * HARD-03: no short-circuit — pass must tolerate ErrorNode. */
    iron_web_await_check(program, arena, diags, target, cancel_flag);

    /* Step 5.6: Web target top-level loader guard (WEB-ASSET-03).
     * Emits E0502 if LoadTexture/LoadSound/LoadFont/LoadModel is called at
     * module level (outside any function body) for --target=web.
     * No-op on native. HARD-03: no short-circuit. */
    iron_web_top_level_loader_check(program, arena, diags, target, cancel_flag);

    if (!g_diagnostics_only) {
        /* Step 5b: Interface implementor collection — build IfaceRegistry */
        result.iface_registry = iron_iface_collect(program, arena);

        /* Step 5c: Dead implementor elimination */
        iron_iface_eliminate_dead(&result.iface_registry, program);
    }

    /* Step 6: Comptime evaluation — replace IRON_NODE_COMPTIME nodes with literals.
     * PRESERVED: comptime on a broken AST is unsafe (const-eval on unresolved
     * symbols is undefined). This guard is semantic, NOT a HARD-03 short-circuit.
     * HARD-02 (Plan 05): mode is now threaded through — LSP mode suppresses
     * every FS side effect inside iron_comptime_apply (cache read/write + the
     * `read_file` builtin). */
    if (diags->error_count == 0) {
        iron_comptime_apply(program, result.global_scope, arena, diags,
                            source_file_dir, force_comptime,
                            source_text, source_len,
                            mode);
    }

    /* Step 7: a global may not depend on itself through its initializer
     * (E0345); comptime values have no dependencies left. */
    if (diags->error_count == 0)
        iron_global_init_order(program, arena, diags, NULL);

    result.has_errors = (diags->error_count > 0);
    /* Phase 3 NAV-15: mark the AST as sealed. Consumers outside the
     * analyzer/parser may freely read but must never write to this
     * Iron_Program. Debug builds trap via IRON_AST_ASSERT_UNSEALED. */
    if (program) {
        program->sealed = true;
    }
    return result;
}

/* Backwards-compatible dispatcher — CLI mode + no cancellation preserves
 * legacy behaviour. HARD-11: iron check passes NULL cancel_flag so no
 * poll site ever fires on the CLI path. */
Iron_AnalyzeResult iron_analyze(Iron_Program *program, Iron_Arena *arena,
                                 Iron_DiagList *diags,
                                 const char *source_file_dir,
                                 const char *source_text, size_t source_len,
                                 bool force_comptime,
                                 IronBuildTarget target) {
    return iron_analyze_with_mode(program, IRON_ANALYSIS_MODE_CLI, arena, diags,
                                   source_file_dir, source_text, source_len,
                                   force_comptime, target, NULL);
}

/* ── iron_analyze_buffer stub (HARD-01 — Plan 01) ─────────────────────────── */
/* Plan 01: delegates to the existing pipeline without semantic change.
 * Plan 02 removes analyzer short-circuits; Plan 03 wires cancellation;
 * Plan 04 adds pthread_once init + parser recursion guard; Plan 05 gates
 * comptime FS I/O on `mode`. */
/* LSP mode with a stdlib prelude: move the buffer's own declarations (those
 * whose span names `filename`) to the front, in order, and the prelude's
 * after them, so editor features that walk decls by position see only the
 * buffer. See Iron_Program.prelude_decl_count. */
static void split_prelude_decls(Iron_Program *program, const char *filename,
                                Iron_Arena *arena) {
    if (!program || !filename || program->decl_count == 0) return;
    int total = program->decl_count;
    Iron_Node **prelude = (Iron_Node **)iron_arena_alloc(
        arena, sizeof(Iron_Node *) * (size_t)total, _Alignof(Iron_Node *));
    if (!prelude) return;
    int own = 0, rest = 0;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        const char *fn = d ? d->span.filename : NULL;
        if (!fn || strcmp(fn, filename) == 0) program->decls[own++] = d;
        else prelude[rest++] = d;
    }
    memcpy(program->decls + own, prelude, sizeof(Iron_Node *) * (size_t)rest);
    program->decl_count = own;
    program->prelude_decl_count = rest;
}

Iron_AnalyzeResult iron_analyze_buffer(const char         *source,
                                        size_t              len,
                                        const char         *filename,
                                        IronAnalysisMode    mode,
                                        Iron_Arena         *arena,
                                        Iron_DiagList      *diags,
                                        const _Atomic bool *cancel_flag,
                                        int                 user_source_start_line) {
    return iron_analyze_buffer_for_target(source, len, filename, mode, arena, diags,
                                          cancel_flag, user_source_start_line,
                                          IRON_TARGET_NATIVE);
}

/* As iron_analyze_buffer, for a build target: `ironc check --target web`
 * runs the web-only passes (E0501 for `await`), which it skipped. */
static Iron_AnalyzeResult analyze_buffer_once(const char         *source,
                                                  size_t              len,
                                                  const char         *filename,
                                                  IronAnalysisMode    mode,
                                                  Iron_Arena         *arena,
                                                  Iron_DiagList      *diags,
                                                  const _Atomic bool *cancel_flag,
                                                  int                 user_source_start_line,
                                                  IronBuildTarget     target) {
    Iron_AnalyzeResult result = { .global_scope = NULL, .has_errors = false,
                                   .program = NULL };

    /* HARD-05: pipeline-entry cancel check. Emit a NOTE-level diagnostic so
     * the caller can tell the difference between "no work" and "cancelled
     * before any work" (exit-code semantics unchanged because NOTE does not
     * bump error_count). */
    if (iron_cancel_requested(cancel_flag)) {
        Iron_Span entry_span = iron_span_make(filename ? filename : "<anon>",
                                               1, 1, 1, 1);
        iron_diag_emit(diags, arena, IRON_DIAG_NOTE,
                       IRON_ERR_CANCELLED, entry_span,
                       "compilation cancelled", NULL);
        return result;
    }

    Iron_Lexer lexer = iron_lexer_create(source, filename, arena, diags);
    iron_lexer_set_cancel_flag(&lexer, cancel_flag); /* HARD-05 */
    /* The lines above the caller's own source are the prelude it prepended:
     * the file markers there are honored, an `@file:` comment in the
     * caller's source is not (see diagnostics.h). */
    iron_lexer_set_user_start_line(
        &lexer, user_source_start_line > 1 ? (uint32_t)user_source_start_line : 1);
    Iron_Token *tokens = iron_lex_all(&lexer);

    /* HARD-05: pipeline-stage boundary check between lex and parse. */
    if (iron_cancel_requested(cancel_flag)) {
        arrfree(tokens);
        return result;
    }

    int token_count = (int)arrlen(tokens);
    Iron_Parser parser = iron_parser_create(tokens, token_count, source,
                                            filename, arena, diags);
    iron_parser_set_mode(&parser, mode); /* HARD-02: LSP mode disables cascade suppression */
    /* v3 grammar strictness: only `ironc check --lenient` turns it off.
     * The language server parses strictly too, so the editor shows the
     * same errors as `ironc check` (#361): the strict checks (E0260 to
     * E0264) reject removed v2 declarations, not partial input. */
    parser.v3_strict_mode = (mode != IRON_ANALYSIS_MODE_CLI_LENIENT);
    parser.user_source_start_line = user_source_start_line;
    iron_parser_set_cancel_flag(&parser, cancel_flag); /* HARD-05 */
    parser.want_text = g_diagnostics_only && iron_check_reuse_wanted();
    Iron_Node *ast = iron_parse(&parser);
    arrfree(tokens);
    /* What the text of a program that did not parse says is not known. */
    if (diags->error_count > 0 && ast->kind == IRON_NODE_PROGRAM)
        ((Iron_Program *)ast)->texts = NULL;
    /* Phase 3 NAV-15: expose the parsed AST in the result even when we
     * bail out to cancellation between passes — NAV consumers can still
     * render partial trees. */
    result.program = (Iron_Program *)ast;

    /* HARD-05: pipeline-stage boundary check between parse and analyze. */
    if (iron_cancel_requested(cancel_flag)) {
        return result;
    }

    /* HARD-02/HARD-03/HARD-05: mode + cancel_flag are threaded into
     * iron_analyze_with_mode so each pass runs unconditionally with
     * cooperative cancellation observable at pass boundaries and inside
     * each switch-over-kind walker (Plan 03 Task 02). */
    result = iron_analyze_with_mode((Iron_Program *)ast, mode, arena, diags,
                                    NULL, NULL, 0, false, target,
                                    cancel_flag);
    if (mode == IRON_ANALYSIS_MODE_LSP && user_source_start_line > 0) {
        split_prelude_decls((Iron_Program *)ast, filename, arena);
    }
    (void)len;
    return result;
}

/* As iron_analyze_buffer, for a build target: `ironc check --target web`
 * runs the web-only passes (E0501 for `await`), which it skipped.
 *
 * When the caller asked for it (stdlib_reach.h), the standard library
 * bodies the program cannot reach are set aside. If a kept function turns
 * out to reach one, that analysis is dropped, its diagnostics with it, and
 * the buffer is analyzed again whole. */
Iron_AnalyzeResult iron_analyze_buffer_for_target(const char         *source,
                                                  size_t              len,
                                                  const char         *filename,
                                                  IronAnalysisMode    mode,
                                                  Iron_Arena         *arena,
                                                  Iron_DiagList      *diags,
                                                  const _Atomic bool *cancel_flag,
                                                  int                 user_source_start_line,
                                                  IronBuildTarget     target) {
    int mark = diags->count;
    iron_stdlib_elide_begin();
    Iron_AnalyzeResult result = analyze_buffer_once(source, len, filename, mode, arena, diags,
                                                    cancel_flag, user_source_start_line, target);
    if (!iron_stdlib_elide_void() || iron_cancel_requested(cancel_flag)) {
        iron_stdlib_elide_begin();
        return result;
    }
    iron_diaglist_truncate(diags, mark);
    bool requested = iron_stdlib_elide_requested();
    iron_stdlib_elide_request(false);
    iron_stdlib_elide_begin();
    iron_stdlib_elide_fell_back();
    if (getenv("IRON_STDLIB_TRACE"))
        fprintf(stderr, "stdlib-elide: fall-back %d\n", iron_stdlib_elide_fallbacks());
    result = analyze_buffer_once(source, len, filename, mode, arena, diags, cancel_flag,
                                 user_source_start_line, target);
    iron_stdlib_elide_request(requested);
    return result;
}
