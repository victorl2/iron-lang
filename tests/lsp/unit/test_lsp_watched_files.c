/* test_lsp_watched_files -- Phase 2 Plan 04 Task 02 (CORE-13).
 *
 * Asserts:
 *   1. ilsp_workspace_classify correctly tags *.iron / iron.toml /
 *      unknown paths (iron.lock is unknown: Iron has no lockfile).
 *   2. ilsp_workspace_path_from_uri round-trips file:// URIs into
 *      absolute paths, including URL-decoded ones.
 *   3. ilsp_workspace_find_root walks up from a nested path to locate a
 *      test fixture directory containing an iron.toml sentinel.
 *   4. The didChangeWatchedFiles handler dispatches through the handler
 *      registry for the 4 canonical event types -- source-open,
 *      source-not-open, manifest, unknown -- without raising errors
 *      and without corrupting server state. */
#include "unity.h"

#include "lsp/server/server.h"
#include "lsp/server/dispatch.h"
#include "lsp/server/document_uri.h"
#include "lsp/store/document.h"
#include "lsp/store/workspace.h"
#include "lsp/transport/writer.h"
#include "lsp/facade/types.h"
#include "lsp/facade/compile.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "support/posix_test.h"

void setUp(void) {}
void tearDown(void) {}

/* ── Helper: build a minimal server for dispatcher-driven events ──── */
typedef struct {
    IronLsp_Server  server;
    IronLsp_Writer *writer;
    FILE           *sink;
    char           *sink_buf;
    size_t          sink_len;
    Iron_Arena      arena;
} Harness;

extern IronLsp_CancelRegistry *ilsp_cancel_registry_create(void);
extern void                    ilsp_cancel_registry_destroy(IronLsp_CancelRegistry *);
extern IronLsp_DynRegister    *ilsp_dyn_register_create(void);
extern void                    ilsp_dyn_register_destroy(IronLsp_DynRegister *);

static void harness_init(Harness *h) {
    memset(h, 0, sizeof(*h));
    h->sink     = open_memstream(&h->sink_buf, &h->sink_len);
    h->writer   = ilsp_writer_create(h->sink);
    h->arena    = iron_arena_create(16 * 1024);
    h->server.lifecycle         = ILSP_LIFECYCLE_RUNNING;  /* pass gate */
    h->server.writer            = h->writer;
    h->server.cancels           = ilsp_cancel_registry_create();
    h->server.dyn_reg           = ilsp_dyn_register_create();
    h->server.position_encoding = ILSP_ENC_UTF16;
    h->server.documents         = NULL;
    atomic_store(&h->server.next_request_id, 1);
}

static void harness_destroy(Harness *h) {
    while (ilsp_writer_drain_one(h->writer)) { /* spin */ }
    ilsp_writer_destroy(h->writer);
    fclose(h->sink);
    free(h->sink_buf);
    ilsp_cancel_registry_destroy(h->server.cancels);
    ilsp_dyn_register_destroy(h->server.dyn_reg);
    /* Free any remaining open documents. */
    if (h->server.documents) {
        for (ptrdiff_t i = 0; i < shlen(h->server.documents); i++) {
            ilsp_document_destroy(h->server.documents[i].value);
        }
        shfree(h->server.documents);
    }
    iron_arena_free(&h->arena);
}

/* ── Test 1: classify ──────────────────────────────────────────────── */
static void test_classify_paths(void) {
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_SOURCE,
        ilsp_workspace_classify("file:///tmp/foo.iron"));
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_SOURCE,
        ilsp_workspace_classify("/home/u/x.iron"));
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_MANIFEST,
        ilsp_workspace_classify("file:///home/u/proj/iron.toml"));
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_MANIFEST,
        ilsp_workspace_classify("iron.toml"));
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_UNKNOWN,
        ilsp_workspace_classify("file:///home/u/proj/iron.lock"));
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_UNKNOWN,
        ilsp_workspace_classify("file:///tmp/readme.md"));
    TEST_ASSERT_EQUAL_INT(ILSP_WATCHED_UNKNOWN,
        ilsp_workspace_classify(NULL));
}

/* ── Test 2: path from URI ─────────────────────────────────────────── */
static void test_path_from_uri(void) {
    char *p = ilsp_workspace_path_from_uri("file:///home/u/proj/main.iron");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_STRING("/home/u/proj/main.iron", p);
    free(p);

    /* URL-decoding. */
    char *p2 = ilsp_workspace_path_from_uri("file:///home/u/my%20proj/a.iron");
    TEST_ASSERT_NOT_NULL(p2);
    TEST_ASSERT_EQUAL_STRING("/home/u/my proj/a.iron", p2);
    free(p2);

#ifdef _WIN32
    char *drive = ilsp_workspace_path_from_uri("file:///c%3a/project/with%23name.iron");
    char *key = ilsp_workspace_canonical_path(drive);
    TEST_ASSERT_EQUAL_STRING("C:/project/with#name.iron", key);
    free(key);
    free(drive);
#endif

    /* Non-file:// URI. */
    char *p3 = ilsp_workspace_path_from_uri("http://example.com/x");
    TEST_ASSERT_NULL(p3);
}

/* ── Test 3: find_root walks up ────────────────────────────────────── */
static void test_find_root(void) {
    /* Create a scratch directory tree with iron.toml at the top. */
    char tmpl[] = IRON_TEST_TMP "/ironls_wsXXXXXX";
    char *root  = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL(root);

    /* Write iron.toml. */
    char toml[1024];
    snprintf(toml, sizeof(toml), "%s/iron.toml", root);
    FILE *f = fopen(toml, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("name = \"test\"\n", f);
    fclose(f);

    /* Nested directory. */
    char nested[1024];
    snprintf(nested, sizeof(nested), "%s/src/deep", root);
    char src_dir[1024];
    snprintf(src_dir, sizeof(src_dir), "%s/src", root);
    TEST_ASSERT_EQUAL_INT(0, mkdir(src_dir, 0755));
    TEST_ASSERT_EQUAL_INT(0, mkdir(nested, 0755));

    /* Find root from the deep directory. */
    char *found = ilsp_workspace_find_root(nested);
    TEST_ASSERT_NOT_NULL(found);
    TEST_ASSERT_EQUAL_STRING(root, found);
    free(found);

    /* Find root from a file inside the deep dir. */
    char deepfile[1280];
    snprintf(deepfile, sizeof(deepfile), "%s/main.iron", nested);
    FILE *fd = fopen(deepfile, "w");
    if (fd) { fputs("fun main(){}\n", fd); fclose(fd); }
    char *found2 = ilsp_workspace_find_root(deepfile);
    TEST_ASSERT_NOT_NULL(found2);
    TEST_ASSERT_EQUAL_STRING(root, found2);
    free(found2);

    /* Cleanup. */
    remove(deepfile);
    rmdir(nested);
    rmdir(src_dir);
    remove(toml);
    rmdir(root);
}

/* ── Test 4: didChangeWatchedFiles routes through dispatcher ───────── */
static void test_watched_files_dispatcher(void) {
    Harness h; harness_init(&h);

    h.server.client_supports_diagnostic_refresh = true;
    /* Open a document so "source stale" path applies to it. */
    /* An open document is kept under its canonical URI, as didOpen keeps
     * it: /tmp is a symbolic link on macOS, and the event below names the
     * file through it. */
    char tracked[256];
    const char *key = ilsp_document_key("file:///tmp/tracked.iron", &h.arena);
    TEST_ASSERT_NOT_NULL(key);
    TEST_ASSERT_TRUE(strlen(key) < sizeof(tracked));
    strcpy(tracked, key);
    IronLsp_Document *d = ilsp_document_create(tracked, "fun main(){}", 12, 1);
    sh_new_strdup(h.server.documents);
    shput(h.server.documents, tracked, d);

    /* 4a. Event for the open source file (stale-on-disk). */
    const char *body1 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeWatchedFiles\","
        "\"params\":{\"changes\":["
        "{\"uri\":\"file:///tmp/tracked.iron\",\"type\":2}"
        "]}}";
    ilsp_dispatch_route(&h.server, body1, strlen(body1), &h.arena);

    /* 4b. Event for an unknown source URI. */
    const char *body2 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeWatchedFiles\","
        "\"params\":{\"changes\":["
        "{\"uri\":\"file:///tmp/unknown.iron\",\"type\":1}"
        "]}}";
    ilsp_dispatch_route(&h.server, body2, strlen(body2), &h.arena);

    /* 4c. Event for iron.toml. */
    const char *body3 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeWatchedFiles\","
        "\"params\":{\"changes\":["
        "{\"uri\":\"file:///tmp/proj/iron.toml\",\"type\":2}"
        "]}}";
    ilsp_dispatch_route(&h.server, body3, strlen(body3), &h.arena);

    /* 4d. Event for a non-Iron file (iron.lock is no longer special). */
    const char *body4 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeWatchedFiles\","
        "\"params\":{\"changes\":["
        "{\"uri\":\"file:///tmp/proj/iron.lock\",\"type\":3}"
        "]}}";
    ilsp_dispatch_route(&h.server, body4, strlen(body4), &h.arena);

    /* JSON-RPC responses are never enqueued here (these are all
     * notifications, not requests).  However, starting in Phase 3 Plan
     * 06 (NAV-13, D-12), the server DOES enqueue a
     * workspace/diagnostic/refresh notification for every manifest
     * event and for every non-open source invalidation.  Drain
     * every queued item and verify:
     *   - Any drained body must be a notification body (no "id" field).
     *   - 4b (unknown non-open source) and 4c emit one
     *     workspace/diagnostic/refresh each; 4d is a silent no-op.
     *   - 4a (open source) does NOT emit refresh (open docs use
     *     publishDiagnostics push). */
    int drained_count = 0;
    while (ilsp_writer_drain_one(h.writer)) { drained_count++; }
    /* 4b + 4c -> 2 refresh notifications. 4a is open so it does not
     * emit; manifest events always emit; unknown files never do. */
    TEST_ASSERT_EQUAL_INT(2, drained_count);

    /* Document map should still contain the tracked URI. */
    TEST_ASSERT_TRUE(shgeti(h.server.documents, tracked) >= 0);

    harness_destroy(&h);
}

static void test_navigation_shares_checked_files(void) {
    Harness h;
    harness_init(&h);
    char text[] = "func example() -> Int { return 1 }\n";
    IronLsp_Document doc = { .uri = "file:///tmp/nav%20cache.iron",
                             .text = text, .text_len = strlen(text) };
    Iron_Program *first = ilsp_facade_checked_program(&h.server, "/tmp/nav cache.iron",
                                                      text, doc.text_len, NULL, &h.arena);
    TEST_ASSERT_NOT_NULL(first);
    struct Iron_BorrowResult *borrow = NULL;
    _Atomic bool cancel = false;
    IronLsp_CompileRequest req = { .server = &h.server, .borrow_out = &borrow,
                                   .cancel_flag = &cancel };
    Iron_DiagList diags = iron_diaglist_create();
    TEST_ASSERT_EQUAL_PTR(first, ilsp_facade_compile_for_nav(&doc, &req, &h.arena, &diags));
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_NOT_NULL(borrow);
    struct Iron_BorrowResult *saved = borrow;
    iron_diaglist_free(&diags);

    /* A completion's alternate text and the full document can coexist.
     * Same length and version, different bytes. */
    char *digit = strchr(text, '1');
    *digit = 'x';
    Iron_Program *changed = ilsp_facade_compile_for_nav(&doc, &req, &h.arena, &diags);
    TEST_ASSERT_NOT_NULL(changed);
    TEST_ASSERT_TRUE(changed != first);
    TEST_ASSERT_TRUE(diags.error_count > 0);
    int errors = diags.error_count;
    iron_diaglist_free(&diags);
    TEST_ASSERT_EQUAL_PTR(changed, ilsp_facade_compile_for_nav(&doc, &req, &h.arena, &diags));
    TEST_ASSERT_EQUAL_INT(errors, diags.error_count);

    *digit = '1';
    atomic_store(&cancel, true);
    Iron_DiagList again = iron_diaglist_create();
    TEST_ASSERT_NULL(ilsp_facade_compile_for_nav(&doc, &req, &h.arena, &again));
    TEST_ASSERT_NULL(borrow);
    atomic_store(&cancel, false);
    TEST_ASSERT_EQUAL_PTR(first, ilsp_facade_compile_for_nav(&doc, &req, &h.arena, &again));
    TEST_ASSERT_EQUAL_PTR(saved, borrow);
    ilsp_facade_invalidate_checked(&h.server);
    /* The request arena still pins both results, including diagnostics. */
    TEST_ASSERT_TRUE(first->decl_count > 0);
    TEST_ASSERT_NOT_NULL(diags.items[0].message);
    TEST_ASSERT_TRUE(first != ilsp_facade_compile_for_nav(&doc, &req, &h.arena, &again));
    iron_diaglist_free(&diags);
    iron_diaglist_free(&again);
    ilsp_facade_invalidate_checked(&h.server);
    harness_destroy(&h);
}

static void test_manifest_drops_checked_programs_for_all_buffers(void) {
    Harness h;
    harness_init(&h);
    const char text[] = "func example() {}\n";
    const char *paths[] = {"/tmp/first.iron", "/tmp/second.iron"};
    Iron_Program *first[2];
    for (size_t i = 0; i < 2; i++) {
        first[i] = ilsp_facade_checked_program(&h.server, paths[i], text, sizeof(text) - 1,
                                               NULL, &h.arena);
        TEST_ASSERT_NOT_NULL(first[i]);
    }
    for (size_t i = 0; i < 2; i++)
        TEST_ASSERT_EQUAL_PTR(first[i], ilsp_facade_checked_program(&h.server, paths[i], text,
                              sizeof(text) - 1, NULL, &h.arena));

    const char event[] = "{\"jsonrpc\":\"2.0\",\"method\":\"workspace/didChangeWatchedFiles\","
                         "\"params\":{\"changes\":[{\"uri\":\"file:///tmp/iron.toml\",\"type\":2}]}}";
    ilsp_dispatch_route(&h.server, event, sizeof(event) - 1, &h.arena);
    for (size_t i = 0; i < 2; i++) {
        Iron_Program *next = ilsp_facade_checked_program(&h.server, paths[i], text,
                              sizeof(text) - 1, NULL, &h.arena);
        TEST_ASSERT_NOT_NULL(next);
        TEST_ASSERT_TRUE(first[i] != next);
    }
    ilsp_facade_invalidate_checked(&h.server);
    harness_destroy(&h);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_classify_paths);
    RUN_TEST(test_path_from_uri);
    RUN_TEST(test_find_root);
    RUN_TEST(test_watched_files_dispatcher);
    RUN_TEST(test_navigation_shares_checked_files);
    RUN_TEST(test_manifest_drops_checked_programs_for_all_buffers);
    return UNITY_END();
}
