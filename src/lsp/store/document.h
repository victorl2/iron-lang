#ifndef IRON_LSP_STORE_DOCUMENT_H
#define IRON_LSP_STORE_DOCUMENT_H

/* Phase 2 Plan 04 Task 02 (CORE-09, CORE-10, CORE-12) -- Document store.
 *
 * Per-document state: flat UTF-8 buffer + line_starts[] index + SHA-256
 * integrity hash + URI + version. The buffer is malloc'd / realloc'd --
 * this is the deliberate arena exception documented in CLAUDE.md (the
 * arena allocator has no realloc-in-place or free-individual semantics,
 * and documents outlive a single request).
 *
 * Lifecycle:
 *   - ilsp_document_create: malloc doc struct, copy initial text, build
 *     line index, compute SHA-256, store version.
 *   - ilsp_document_apply_full_replace: drop buffer, copy new text,
 *     rebuild index, bump version.
 *   - ilsp_document_apply_incremental: convert LSP Range to byte offsets,
 *     memmove tail + memcpy new text, grow cap if needed, rebuild index,
 *     bump version.
 *   - ilsp_document_destroy: free buffer + line index + uri + doc.
 *
 * Thread discipline: a given doc is mutated ONLY on the main dispatcher
 * thread, which also serves every request. The document's AST worker
 * runs on its own thread and reads the document only through
 * ilsp_document_snapshot; text_lock orders that copy against the edits:
 * the main thread holds it (ilsp_document_lock) around each didChange
 * batch, so a snapshot never sees half a batch or a version that does not
 * match the text. */

#include <setjmp.h>

/* The SIGABRT recovery point. POSIX keeps the signal mask with sigsetjmp;
 * Windows raises SIGABRT synchronously from abort() and has only setjmp. */
#ifdef _WIN32
typedef jmp_buf ilsp_jmp_buf;
#define ILSP_SETJMP(buf)       setjmp(buf)
#define ILSP_LONGJMP(buf, val) longjmp((buf), (val))
#else
typedef sigjmp_buf ilsp_jmp_buf;
#define ILSP_SETJMP(buf)       sigsetjmp((buf), 1)
#define ILSP_LONGJMP(buf, val) siglongjmp((buf), (val))
#endif
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lsp/store/line_index.h"
#include "lsp/facade/types.h"   /* IronLsp_PositionEncoding, IronLsp_Range */
#include "runtime/iron_runtime.h"  /* iron_thread_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declaration: the per-document mailbox is Plan 05's coalescing
 * message queue for the ASTWorker thread. Header lives in
 * lsp/workers/mailbox.h. */
struct IronLsp_Mailbox;

typedef struct IronLsp_Document {
    char              *uri;          /* canonical file URI used in analysis and lookup */
    char              *editor_uri;   /* spelling supplied by didOpen */
    uint32_t           generation;   /* changes when the URI is reopened */
    int32_t            version;      /* last applied textDocument version. */

    /* Last full semantic-token stream, retained across edits for delta
     * requests. Owned by the dispatcher and freed at didClose. */
    uint32_t          *token_data;
    size_t             token_count;
    uint32_t           token_serial;
    bool               tokens_current;

    char              *text;         /* malloc'd + realloc'd UTF-8 buffer. */
    size_t             text_len;     /* live byte count (not including cap slack). */
    size_t             text_cap;     /* allocated capacity. */

    IronLsp_LineIndex  line_idx;     /* rebuilt on every edit. */

    uint8_t            sha256[32];   /* hash of text[0..text_len]. */

    /* Held while an edit changes text / line_idx / version, and while the
     * AST worker copies them (ilsp_document_snapshot). */
    iron_mutex_t       text_lock;
    bool               owns_lock;    /* false in a snapshot */

    /* ── Plan 05 fields ───────────────────────────────────────────────── */
    /* Per-document mailbox + worker thread. Owned by this document;
     * created in ilsp_document_create_with_worker (or lazily by the
     * handlers_document didOpen path) and torn down in destroy. */
    struct IronLsp_Mailbox *mailbox;
    iron_thread_t           worker_thread;
    bool                    worker_started;

    /* SIGABRT boundary: the ASTWorker does sigsetjmp(abort_jmp, 1) before
     * each call into the facade; the SIGABRT handler siglongjmp's here
     * if TLS ilsp_current_doc_tls points at this document. */
    ilsp_jmp_buf            abort_jmp;
    uint32_t                abort_count;      /* number of SIGABRT strikes observed */
    _Atomic bool            quarantined;      /* >=2 strikes -> true; worker skips compiles */
    _Atomic bool            shutdown;         /* set by destroy before joining worker */
} IronLsp_Document;

/* Create a new document. Copies `text` into a fresh malloc'd buffer.
 * Returns NULL on OOM. */
IronLsp_Document *ilsp_document_create(const char *uri,
                                        const char *text, size_t len,
                                        int32_t     version);

/* Destroy: frees uri, text, line index, and the struct itself. */
void ilsp_document_destroy(IronLsp_Document *doc);

/* Apply a full-text replace. Bumps version after success. Returns
 * false if new_version is not strictly greater than the current version
 * (version monotonicity guard; T-02-13 mitigation). */
bool ilsp_document_apply_full_replace(IronLsp_Document *doc,
                                       const char *new_text, size_t new_len,
                                       int32_t      new_version);

/* Apply an incremental range replacement. `range` columns are in the
 * negotiated encoding `enc`. Returns false on version regression
 * (T-02-13) or out-of-bounds range (T-02-09). On false, the document
 * state is unchanged. */
bool ilsp_document_apply_incremental(IronLsp_Document        *doc,
                                      IronLsp_Range            range,
                                      const char              *new_text,
                                      size_t                   new_len,
                                      IronLsp_PositionEncoding enc,
                                      int32_t                  new_version);

/* Hold the document's text_lock around a batch of edits (the apply
 * functions do not lock), so the AST worker's snapshot sees whole
 * versions. */
void ilsp_document_lock(IronLsp_Document *doc);
void ilsp_document_unlock(IronLsp_Document *doc);

/* Copy uri (shared, not owned), text, line index and version into `out`
 * under the document's lock, for the AST worker: it analyzes the copy
 * while the main thread applies later edits, and the diagnostics it
 * publishes then carry the version of the text they were computed on.
 * Returns false on OOM. Free with ilsp_document_snapshot_free. */
bool ilsp_document_snapshot(IronLsp_Document *doc, IronLsp_Document *out);
void ilsp_document_snapshot_free(IronLsp_Document *snap);

/* Utility: convert an LSP Position to a byte offset within doc->text.
 * Exposed for test harnesses + facade callers. Returns doc->text_len on
 * out-of-bounds. */
size_t ilsp_document_position_to_byte(const IronLsp_Document  *doc,
                                       uint32_t                 line,
                                       uint32_t                 character,
                                       IronLsp_PositionEncoding enc);

#ifdef __cplusplus
}
#endif

#endif /* IRON_LSP_STORE_DOCUMENT_H */
