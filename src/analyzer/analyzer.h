#ifndef IRON_ANALYZER_H
#define IRON_ANALYZER_H

#include "parser/ast.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "analyzer/iface_collect.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "cli/build.h"
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>

/* ── Analysis mode (HARD-02 + Phase 9 D-11) ───────────────────────────────── */
/* Controls compile-time side effects, cascade-suppression behaviour, AND v3
 * grammar-strictness enforcement.
 *
 *   CLI         — legacy `ironc check`/`ironc build` defaults: comptime FS
 *                 I/O enabled, cascade-suppression on, v3_strict_mode = true.
 *   LSP         — comptime FS I/O disabled (HARD-04), cascade-suppression
 *                 disabled (HARD-02 — every diagnostic surfaces;
 *                 the client dedupes), v3_strict_mode = true, so the
 *                 editor reports the errors `ironc check` does (#361).
 *                 The strict checks reject removed v2 declarations, not
 *                 partial input, so completion and hover on code being
 *                 typed are unaffected.
 *   CLI_LENIENT — same as CLI for FS / cascade behavior, but with
 *                 v3_strict_mode = false. Used by `ironc check --lenient`
 *                 to honor the inverse of `--strict-v3`. Phase 9 D-11
 *                 Option A: extending the enum is a smaller blast radius
 *                 (3 edit sites) than threading a parallel `bool strict_v3`
 *                 argument through the analyzer entry. */
typedef enum {
    IRON_ANALYSIS_MODE_CLI         = 0,
    IRON_ANALYSIS_MODE_LSP         = 1,
    IRON_ANALYSIS_MODE_CLI_LENIENT = 2
} IronAnalysisMode;

/* Result of running the full analysis pipeline. */
typedef struct {
    Iron_Scope         *global_scope;   /* root of scope tree */
    Iron_IfaceRegistry  iface_registry; /* interface implementor map */
    bool                has_errors;     /* true if any semantic errors occurred */
    /* Phase 3 NAV-15: AST root. Always set to the parsed Iron_Program
     * (even when has_errors is true, so NAV consumers can still walk
     * partial trees). For iron_analyze(), which takes program as an
     * input, this mirrors the input pointer. For iron_analyze_buffer,
     * which owns the parse, it is the freshly-parsed root. */
    Iron_Program *program;
    /* The borrow checker's stamp for every function (analyzer/borrow.h).
     * Arena-owned; NULL when analysis stopped before that pass. */
    struct Iron_BorrowResult *borrow;
    /* The capabilities of the package's functions (analyzer/caps.h), for
     * `--report-caps`. Arena-owned; NULL when analysis stopped before. */
    struct Iron_CapsResult *caps;
    /* What the functions of the package may allocate and what may stop
     * them, for `--report-allocs` and `--report-panics` (analyzer/may.h).
     * Arena-owned; NULL unless iron_may_request asked for it. */
    struct Iron_MayResult *may;
} Iron_AnalyzeResult;

/* Run the complete semantic analysis pipeline on the given program:
 *   1. Initialize type system
 *   2. Name resolution (two-pass)
 *   3. Type checking
 *   4. Escape analysis
 *   5. Concurrency checks
 *   5.5. Web target `await` reachability check (WEB-RUNTIME-04)
 *   6. Comptime evaluation (if no errors)
 *
 * source_file_dir: directory of the source .iron file, for read_file() path
 *   resolution in comptime expressions.  Pass NULL if unknown.
 * source_text/len: full source text used as comptime cache key.  Pass NULL/0
 *   to skip caching.
 * force_comptime: bypass cache and re-evaluate all comptime expressions.
 * target: build target enum from IronBuildOpts.target. Used to gate
 *   web-specific analyzer passes (WEB-RUNTIME-04).
 *
 * Returns result with global scope and error flag.
 * If has_errors is true, the program should NOT be passed to codegen.
 * All errors are accumulated in diags.
 */
Iron_AnalyzeResult iron_analyze(Iron_Program *program, Iron_Arena *arena,
                                 Iron_DiagList *diags,
                                 const char *source_file_dir,
                                 const char *source_text, size_t source_len,
                                 bool force_comptime,
                                 IronBuildTarget target);

/* HARD-02 / HARD-03 / HARD-05: mode-aware, cancel-aware analyzer dispatcher.
 * Identical to iron_analyze() but carries an IronAnalysisMode (so downstream
 * passes and the comptime stage can gate LSP-specific behaviour) and a
 * cancel flag (NULL means never cancel; threaded into every pass walker).
 * iron_analyze() is a thin delegator that passes IRON_ANALYSIS_MODE_CLI and
 * a NULL cancel_flag. */
Iron_AnalyzeResult iron_analyze_with_mode(Iron_Program *program,
                                           IronAnalysisMode mode,
                                           Iron_Arena *arena,
                                           Iron_DiagList *diags,
                                           const char *source_file_dir,
                                           const char *source_text, size_t source_len,
                                           bool force_comptime,
                                           IronBuildTarget target,
                                           const _Atomic bool *cancel_flag);

/* Whether the analyses on this thread are asked for their diagnostics alone
 * (default false; `ironc check` turns it on unless it reports on the borrow
 * check). What only code generation, the reports and the editor read is then
 * not computed: the marks of functions that take the address of a local, the
 * interface registry (left empty) and what each function reaches, except
 * where a diagnostic depends on it (borrow_reach.c). */
void iron_analysis_set_diagnostics_only(bool on);
bool iron_analysis_diagnostics_only(void);

/* What an analysis leaves on its thread (the generic instances and the
 * interface answers) is released when its arena is freed on the same
 * thread. A thread whose last analysis's arena is freed elsewhere (the
 * language server's workers) calls this when it ends. */
void iron_analysis_thread_release(void);

/* ── Unified analysis entry point (HARD-01) ───────────────────────────────── */
/* Unified analysis entry used by both `iron check` and the future LSP facade.
 *
 * Preconditions:
 *   - `source` points to `len` bytes of Iron source; `filename` is either
 *     arena-interned by the caller or the impl copies it into `arena`.
 *   - `arena` is caller-owned. iron_analyze_buffer MUST NOT create its own
 *     arena on the analysis path (HARD-06).
 *   - `diags` is caller-owned; iron_analyze_buffer accumulates into it.
 *   - `cancel_flag` may be NULL (meaning "never cancel") or point to a
 *     caller-owned `_Atomic bool`.
 *
 * Cancellation (HARD-05, wired in Plan 03):
 *   When *cancel_flag becomes true, returns at the next safepoint with
 *   partial diagnostics plus a NOTE-level IRON_ERR_CANCELLED meta-diagnostic.
 *
 * Thread safety (HARD-07, wired in Plan 04):
 *   Safe to call concurrently from multiple threads provided each call
 *   uses its own arena, diags, and cancel_flag. The primitive type
 *   singletons (iron_types_init) are pthread_once-guarded.
 *
 * Returns Iron_AnalyzeResult with the same shape as iron_analyze().
 */
/* `user_source_start_line` is the 1-based line where the caller's own
 * source begins. Decls whose span.line is below this value are treated
 * as stdlib (implicitly pub) by the resolver's visibility carve-out.
 * Pass 0 when no stdlib was prepended (LSP buffer mode), or
 * `prepended_lines + 1` when the caller prepended stdlib above the user
 * source (CLI check / build pipelines). */
Iron_AnalyzeResult iron_analyze_buffer(const char         *source,
                                        size_t              len,
                                        const char         *filename,
                                        IronAnalysisMode    mode,
                                        Iron_Arena         *arena,
                                        Iron_DiagList      *diags,
                                        const _Atomic bool *cancel_flag,
                                        int                 user_source_start_line);

Iron_AnalyzeResult iron_analyze_buffer_for_target(const char         *source,
                                                  size_t              len,
                                                  const char         *filename,
                                                  IronAnalysisMode    mode,
                                                  Iron_Arena         *arena,
                                                  Iron_DiagList      *diags,
                                                  const _Atomic bool *cancel_flag,
                                                  int                 user_source_start_line,
                                                  IronBuildTarget     target);

#endif /* IRON_ANALYZER_H */
