#ifndef IRON_LSP_FACADE_COMPILE_H
#define IRON_LSP_FACADE_COMPILE_H

/* Phase 2 Plan 05 Task 02 (CORE-16, CORE-17, CORE-22) -- Compilation
 * facade.
 *
 * ilsp_facade_compile is the SINGLE call site for iron_analyze_buffer
 * from anywhere in src/lsp. Every other TU that wants diagnostics for
 * a document must go through this function. This invariant is what
 * makes the CORE-22 parity proof tractable: if parity holds on the
 * facade's output, it holds for the whole LSP.
 *
 * The facade owns a per-request Iron_Arena (64 KB) and Iron_DiagList,
 * passes IRON_ANALYSIS_MODE_LSP, and routes the cancel_flag through
 * unchanged. On success it translates Iron_Diagnostic -> LSP Diagnostic
 * via src/lsp/facade/diagnostics.c and enqueues a
 * publishDiagnostics notification on server->writer. On cancellation
 * (flag observed or IRON_ERR_CANCELLED meta-diag present) the payload
 * is dropped.
 *
 * ilsp_facade_pull_diagnostic is the synchronous variant for the
 * textDocument/diagnostic pull request: it builds a
 * DocumentDiagnosticReport with resultId="v<version>" and enqueues it
 * at ILSP_PRIO_RESPONSE to the given request id.
 *
 * ilsp_facade_compile_pure is the test seam used by the parity harness:
 * it runs iron_analyze_buffer and returns the raw Iron_DiagList via
 * caller-provided arena+diags, without touching the writer queue. */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* Iron_Arena + Iron_DiagList are typedefs over anonymous structs in
 * the analyzer headers, so we can't forward-declare them as
 * `struct Iron_Arena`. Include the headers directly; they're small. */
#include "util/arena.h"               /* Iron_Arena */
#include "diagnostics/diagnostics.h"  /* Iron_DiagList */
#include "parser/ast.h"               /* Iron_Program (typedef) */

struct IronLsp_Server;
struct IronLsp_Document;

#ifdef __cplusplus
extern "C" {
#endif

/* Nearest package compiling this canonical file under src/ or vendor/. */
bool ilsp_package_source_root(const char *path, char *root, size_t cap);

/* Sources used by package analysis, in compilation order. Free each path
 * and release the stb_ds array with arrfree. */
char **ilsp_package_sources(const char *root);

typedef struct IronLsp_CompileRequest {
    int32_t       version;
    _Atomic bool *cancel_flag;   /* NULL means never cancel */
    /* When set, receives the borrow checker's result of this analysis
     * (analyzer/borrow.h; owned by the arena, NULL when the pass did not
     * run). Hover reads a function's stamp and summary from it. */
    struct Iron_BorrowResult **borrow_out;
    /* Navigation on an open buffer may share the server's checked files.
     * Leave NULL for private analyses (workspace index, proposed edits). */
    struct IronLsp_Server *server;
} IronLsp_CompileRequest;

/* Borrow the checked source for navigation. The caller's arena pins
 * the immutable result while a worker may publish another one. */
Iron_Program *ilsp_facade_checked_program(struct IronLsp_Server *server, const char *path,
                                          const char *text, size_t len, _Atomic bool *cancel,
                                          Iron_Arena *lifetime);
void ilsp_facade_invalidate_checked(struct IronLsp_Server *server);

/* Full facade: compile + translate + publishDiagnostics enqueue. */
void ilsp_facade_compile(struct IronLsp_Server   *server,
                          struct IronLsp_Document *doc,
                          const IronLsp_CompileRequest *req);

/* Pull diagnostic: builds DocumentDiagnosticReport, enqueues as a
 * response at ILSP_PRIO_RESPONSE bound to the original request id. */
void ilsp_facade_pull_diagnostic(struct IronLsp_Server   *server,
                                  struct IronLsp_Document *doc,
                                  const char              *request_id);

/* Publish an empty diagnostic list (no version) for a document that was
 * closed: the client clears what the closed file showed, and since the
 * writer is FIFO this comes after any publish its worker sent before it
 * stopped. No-op for a client that pulls diagnostics. */
void ilsp_facade_publish_cleared(struct IronLsp_Server *server,
                                 const char            *uri);

/* Answer a pull diagnostic request with an empty full report (resultId
 * "v0"): for a document that is not open, was closed or quarantined while
 * the request waited, or a pull displaced by a newer one. Every request
 * gets a response. */
void ilsp_facade_pull_diagnostic_empty(struct IronLsp_Server *server,
                                        const char            *request_id);

/* Test seam: run the analyzer only; caller provides + owns arena+diags.
 * Used by tests/lsp/parity/test_parity_ironc_lsp.c to compare against
 * the CLI path without touching the writer queue. */
void ilsp_facade_compile_pure(struct IronLsp_Document      *doc,
                               const IronLsp_CompileRequest *req,
                               Iron_Arena                   *arena,
                               Iron_DiagList                *diags);

/* Phase 3 Plan 03 Task 02 -- NAV seam. Same contract as
 * ilsp_facade_compile_pure but also returns the Iron_Program root so
 * nav handlers can walk the resulting AST. With req->server the program
 * and borrow result are immutable and pinned until arena is freed. The
 * caller still owns its diagnostic list. Preserves CORE-22: still
 * the single iron_analyze_buffer call site (both entries route through
 * a private static helper inside compile.c). */
Iron_Program *ilsp_facade_compile_for_nav(
    struct IronLsp_Document      *doc,
    const IronLsp_CompileRequest *req,
    Iron_Arena                   *arena,
    Iron_DiagList                *diags);

/* The analysis of a document kept for the borrow-check commands
 * (`iron.borrowWhy`, `iron.borrowWhySummary`): reused while the document,
 * its package's other files and the stdlib prelude are the same text byte
 * for byte, made again otherwise. On true the analysis is locked for the
 * caller until ilsp_facade_analysis_release; its pointers are valid until
 * then. *reused says whether it was kept from an earlier request. */
struct Iron_BorrowResult;
typedef struct {
    Iron_Program             *program;
    struct Iron_BorrowResult *borrow;
    const Iron_DiagList      *diags;
} IronLsp_Analysis;

bool ilsp_facade_analysis_acquire(struct IronLsp_Document *doc, IronLsp_Analysis *out,
                                  bool *reused);
void ilsp_facade_analysis_release(void);

/* True when `uri_or_path` (a file:// URI or a path) names a file of the
 * stdlib the buffers are analyzed with: a declaration there is not the
 * user's to rename. */
bool ilsp_facade_is_stdlib_path(const char *uri_or_path);

#ifdef __cplusplus
}
#endif

#endif /* IRON_LSP_FACADE_COMPILE_H */
