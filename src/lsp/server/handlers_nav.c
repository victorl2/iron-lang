/* Phase 3 Plan 03 Task 02/03 -- NAV request dispatchers.
 *
 * 5 handlers live in this TU:
 *   - textDocument/declaration      (Task 02, NAV-03)
 *   - textDocument/definition       (Task 02, NAV-02)
 *   - textDocument/typeDefinition   (Task 02, NAV-04)
 *   - textDocument/documentSymbol   (Task 03, NAV-07)
 *   - workspace/symbol              (Task 03, NAV-08)
 *
 * Each follows the 7-step pattern demonstrated by
 * ilsp_handle_text_document_diagnostic in handlers_document.c:
 *   1. Parse id_v, params, uri, position.
 *   2. Register cancel flag.
 *   3. Look up the open document (NULL for workspace/symbol).
 *   4. Delegate to the facade.
 *   5. If cancelled, drop the response.
 *   6. Build yyjson response with result = array / null.
 *   7. Enqueue at ILSP_PRIO_RESPONSE.
 *
 * Plan 03 does not detect `definitionLinkSupport` client capability;
 * we default to emitting LocationLink[] which every major editor (VSCode,
 * Neovim, Zed) accepts. Plan 04 will add a client-capability cache on
 * IronLsp_Server if necessary. */

#include "lsp/server/document_uri.h"
#include "lsp/facade/compile.h"
#include "analyzer/resolve.h"
#include "analyzer/stdlib_prepend.h"
#include "util/os.h"
#include <limits.h>
#include <sys/stat.h>
#include "lsp/server/handlers_nav.h"
#include "lsp/server/server.h"
#include "lsp/server/cancel.h"
#include "lsp/store/document.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/facade/nav/nav_core.h"
#include "lsp/facade/nav/iface_workspace.h"
#include "lsp/facade/nav/type_hierarchy.h"
#include "lsp/facade/nav/call_hierarchy.h"
#include "lsp/facade/types.h"
#include "lsp/transport/writer.h"
#include "lsp/transport/json.h"
#include "lsp/transport/types.h"
#include "util/arena.h"
#include "vendor/yyjson/yyjson.h"
#include "vendor/stb_ds.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Build and enqueue a response body. Takes arena-owned body bytes and
 * copies them to a malloc'd buffer that ownership transfers to the
 * writer. */
/* LSP clients reject a symbol whose name is empty (VS Code drops the whole
 * outline): a declaration the parser recovered without a name gets a
 * placeholder. */
static const char *symbol_name(const char *name) {
    return name && name[0] ? name : "(unnamed)";
}

static void enqueue_json(IronLsp_Server *s, yyjson_mut_doc *d,
                          Iron_Arena *arena) {
    if (!s || !d || !arena || !s->writer) return;
    size_t len = 0;
    char *body = ilsp_json_write_mut(d, arena, &len);
    if (!body || len == 0) return;
    char *heap = (char *)malloc(len);
    if (!heap) return;
    memcpy(heap, body, len);
    ilsp_writer_enqueue(s->writer, ILSP_PRIO_RESPONSE, heap, len);
}

/* Wrap `result` in { jsonrpc, id, result } and enqueue. */
static void enqueue_result(IronLsp_Server *s, Iron_Arena *arena,
                            yyjson_val *request_id,
                            yyjson_mut_doc *d, yyjson_mut_val *result) {
    ilsp_nav_wrap_response(d, request_id, result);
    enqueue_json(s, d, arena);
}

/* Look up an open document. Returns NULL when unknown. */

/* Shared cancel-flag registration helper. Mirror of the pull-diagnostic
 * path: re-register per-request so the registry owns the pointer. */
static _Atomic bool *register_cancel(IronLsp_Server *s, yyjson_val *id_v) {
    if (!s || !s->cancels) return NULL;
    char *key = ilsp_nav_stringify_id(id_v);
    if (!key) return NULL;
    _Atomic bool *flag = ilsp_cancel_register(s->cancels, key);
    free(key);
    return flag;
}

/* ── LocationLink-returning handlers ──────────────────────────────── */

typedef void (*nav_resolver_t)(IronLsp_Server *,
                                IronLsp_Document *,
                                IronLsp_Position,
                                _Atomic bool *,
                                Iron_Arena *,
                                IronLsp_LocationLink **,
                                size_t *);

/* Shared dispatcher body for definition / declaration / typeDefinition. */
static void handle_locationlink_request(IronLsp_Server *s,
                                          struct yyjson_doc *doc,
                                          Iron_Arena *arena,
                                          nav_resolver_t resolver) {
    (void)arena;  /* per-request arena owned by the dispatcher; we use our own. */
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;

    const char *uri = ilsp_nav_parse_uri(params);
    IronLsp_Position pos = {0};
    bool have_pos = ilsp_nav_parse_position(params, &pos);

    /* Build the response doc upfront so failure paths can emit a
     * well-formed empty-array result rather than leaving the client
     * hanging. */
    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = ilsp_open_document(s, uri);
    if (!d || !have_pos) {
        /* No document or malformed position -> empty array result. */
        yyjson_mut_val *empty = yyjson_mut_arr(rd);
        enqueue_result(s, &body_arena, id_v, rd, empty);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena            work_arena = iron_arena_create(64 * 1024);
    IronLsp_LocationLink *links = NULL;
    size_t                n     = 0;
    resolver(s, d, pos, cancel, &work_arena, &links, &n);

    if (cancel && atomic_load(cancel)) {
        /* Drop silently. */
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    for (size_t i = 0; i < n; i++)
        links[i].target_uri = ilsp_editor_uri(s, links[i].target_uri, &work_arena);
    yyjson_mut_val *arr = ilsp_nav_build_location_link_array(
        rd, links, n, /*client_supports_link=*/true);
    enqueue_result(s, &body_arena, id_v, rd, arr);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

void ilsp_handle_text_document_definition(IronLsp_Server *s,
                                            struct yyjson_doc *doc,
                                            Iron_Arena *arena) {
    (void)arena;
    handle_locationlink_request(s, doc, arena,
                                 ilsp_facade_nav_definition);
}

void ilsp_handle_text_document_declaration(IronLsp_Server *s,
                                             struct yyjson_doc *doc,
                                             Iron_Arena *arena) {
    (void)arena;
    handle_locationlink_request(s, doc, arena,
                                 ilsp_facade_nav_declaration);
}

void ilsp_handle_text_document_type_definition(IronLsp_Server *s,
                                                 struct yyjson_doc *doc,
                                                 Iron_Arena *arena) {
    (void)arena;
    handle_locationlink_request(s, doc, arena,
                                 ilsp_facade_nav_type_definition);
}

/* Phase 3 Plan 05 Task 01 (NAV-05): textDocument/implementation. */
void ilsp_handle_text_document_implementation(IronLsp_Server *s,
                                                 struct yyjson_doc *doc,
                                                 Iron_Arena *arena) {
    (void)arena;
    handle_locationlink_request(s, doc, arena,
                                 ilsp_facade_nav_implementation);
}

/* ── DocumentSymbol ───────────────────────────────────────────────── */

/* Build a JSON object for a single DocSymbol tree node (recursive). */
static yyjson_mut_val *doc_sym_to_json(yyjson_mut_doc *rd,
                                         const IronLsp_DocSymbol *s) {
    yyjson_mut_val *o = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_strcpy(rd, o, "name", symbol_name(s->name));
    if (s->detail) {
        yyjson_mut_obj_add_strcpy(rd, o, "detail", s->detail);
    }
    yyjson_mut_obj_add_int(rd, o, "kind", s->kind);

    /* range */
    yyjson_mut_val *range = yyjson_mut_obj(rd);
    yyjson_mut_val *rs    = yyjson_mut_obj(rd);
    yyjson_mut_val *re    = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_uint(rd, rs, "line",      s->range.start.line);
    yyjson_mut_obj_add_uint(rd, rs, "character", s->range.start.character);
    yyjson_mut_obj_add_uint(rd, re, "line",      s->range.end.line);
    yyjson_mut_obj_add_uint(rd, re, "character", s->range.end.character);
    yyjson_mut_obj_add_val(rd, range, "start", rs);
    yyjson_mut_obj_add_val(rd, range, "end",   re);
    yyjson_mut_obj_add_val(rd, o, "range", range);

    /* selectionRange */
    yyjson_mut_val *srange = yyjson_mut_obj(rd);
    yyjson_mut_val *ss     = yyjson_mut_obj(rd);
    yyjson_mut_val *se     = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_uint(rd, ss, "line",      s->selection_range.start.line);
    yyjson_mut_obj_add_uint(rd, ss, "character", s->selection_range.start.character);
    yyjson_mut_obj_add_uint(rd, se, "line",      s->selection_range.end.line);
    yyjson_mut_obj_add_uint(rd, se, "character", s->selection_range.end.character);
    yyjson_mut_obj_add_val(rd, srange, "start", ss);
    yyjson_mut_obj_add_val(rd, srange, "end",   se);
    yyjson_mut_obj_add_val(rd, o, "selectionRange", srange);

    /* children */
    if (s->child_count > 0) {
        yyjson_mut_val *arr = yyjson_mut_arr(rd);
        for (size_t i = 0; i < s->child_count; i++) {
            yyjson_mut_val *co = doc_sym_to_json(rd, &s->children[i]);
            yyjson_mut_arr_append(arr, co);
        }
        yyjson_mut_obj_add_val(rd, o, "children", arr);
    }
    return o;
}

void ilsp_handle_text_document_document_symbol(IronLsp_Server *s,
                                                 struct yyjson_doc *doc,
                                                 Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;
    const char *uri = ilsp_nav_parse_uri(params);

    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = ilsp_open_document(s, uri);
    if (!d) {
        yyjson_mut_val *empty = yyjson_mut_arr(rd);
        enqueue_result(s, &body_arena, id_v, rd, empty);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena           work_arena = iron_arena_create(64 * 1024);
    IronLsp_DocSymbol   *syms = NULL;
    size_t               n    = 0;
    ilsp_facade_nav_document_symbol(s, d, cancel, &work_arena,
                                     &syms, &n, /*hierarchical=*/true);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *arr = yyjson_mut_arr(rd);
    for (size_t i = 0; i < n; i++) {
        yyjson_mut_val *o = doc_sym_to_json(rd, &syms[i]);
        yyjson_mut_arr_append(arr, o);
    }
    enqueue_result(s, &body_arena, id_v, rd, arr);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

/* ── textDocument/references (Plan 04 Task 01) ────────────────────── */

static yyjson_mut_val *ref_site_to_json(yyjson_mut_doc *rd,
                                         const IronLsp_RefSite *rs) {
    yyjson_mut_val *o = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_strcpy(rd, o, "uri", rs->uri ? rs->uri : "");

    yyjson_mut_val *range = yyjson_mut_obj(rd);
    yyjson_mut_val *rst   = yyjson_mut_obj(rd);
    yyjson_mut_val *ren   = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_uint(rd, rst, "line",      rs->range.start.line);
    yyjson_mut_obj_add_uint(rd, rst, "character", rs->range.start.character);
    yyjson_mut_obj_add_uint(rd, ren, "line",      rs->range.end.line);
    yyjson_mut_obj_add_uint(rd, ren, "character", rs->range.end.character);
    yyjson_mut_obj_add_val(rd, range, "start", rst);
    yyjson_mut_obj_add_val(rd, range, "end",   ren);
    yyjson_mut_obj_add_val(rd, o, "range", range);
    return o;
}

void ilsp_handle_text_document_references(IronLsp_Server *s,
                                             struct yyjson_doc *doc,
                                             Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;

    const char *uri = ilsp_nav_parse_uri(params);
    IronLsp_Position pos = {0};
    bool have_pos = ilsp_nav_parse_position(params, &pos);

    /* includeDeclaration defaults to false per LSP 3.17 §references. */
    bool include_decl = false;
    yyjson_val *ctx = yyjson_obj_get(params, "context");
    if (ctx) {
        yyjson_val *inc = yyjson_obj_get(ctx, "includeDeclaration");
        if (inc && yyjson_is_bool(inc)) include_decl = yyjson_get_bool(inc);
    }

    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = ilsp_open_document(s, uri);
    if (!d || !have_pos) {
        yyjson_mut_val *empty = yyjson_mut_arr(rd);
        enqueue_result(s, &body_arena, id_v, rd, empty);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena       work_arena = iron_arena_create(64 * 1024);
    IronLsp_RefSite *sites = NULL;
    size_t           n     = 0;
    ilsp_facade_nav_references(s, d, pos, include_decl, cancel,
                                 &work_arena, &sites, &n);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *arr = yyjson_mut_arr(rd);
    for (size_t i = 0; i < n; i++) {
        sites[i].uri = ilsp_editor_uri(s, sites[i].uri, &work_arena);
        yyjson_mut_arr_append(arr, ref_site_to_json(rd, &sites[i]));
    }
    enqueue_result(s, &body_arena, id_v, rd, arr);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

/* ── textDocument/hover (Plan 04 Task 02) ─────────────────────────── */

void ilsp_handle_text_document_hover(IronLsp_Server *s,
                                        struct yyjson_doc *doc,
                                        Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;

    const char *uri = ilsp_nav_parse_uri(params);
    IronLsp_Position pos = {0};
    bool have_pos = ilsp_nav_parse_position(params, &pos);

    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = ilsp_open_document(s, uri);
    if (!d || !have_pos) {
        /* Emit result=null for hover misses per LSP 3.17. */
        enqueue_result(s, &body_arena, id_v, rd, yyjson_mut_null(rd));
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena work_arena = iron_arena_create(64 * 1024);
    IronLsp_HoverResult hr = {0};
    ilsp_facade_hover(s, d, pos, cancel, &work_arena, &hr);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *result;
    if (!hr.markdown) {
        result = yyjson_mut_null(rd);
    } else {
        result = yyjson_mut_obj(rd);
        yyjson_mut_val *contents = yyjson_mut_obj(rd);
        yyjson_mut_obj_add_strcpy(rd, contents, "kind", "markdown");
        yyjson_mut_obj_add_strcpy(rd, contents, "value", hr.markdown);
        yyjson_mut_obj_add_val(rd, result, "contents", contents);
        if (hr.has_range) {
            yyjson_mut_val *range = yyjson_mut_obj(rd);
            yyjson_mut_val *rst   = yyjson_mut_obj(rd);
            yyjson_mut_val *ren   = yyjson_mut_obj(rd);
            yyjson_mut_obj_add_uint(rd, rst, "line",      hr.range.start.line);
            yyjson_mut_obj_add_uint(rd, rst, "character", hr.range.start.character);
            yyjson_mut_obj_add_uint(rd, ren, "line",      hr.range.end.line);
            yyjson_mut_obj_add_uint(rd, ren, "character", hr.range.end.character);
            yyjson_mut_obj_add_val(rd, range, "start", rst);
            yyjson_mut_obj_add_val(rd, range, "end",   ren);
            yyjson_mut_obj_add_val(rd, result, "range", range);
        }
    }
    enqueue_result(s, &body_arena, id_v, rd, result);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

/* ── workspace/executeCommand: iron.borrowWhy, iron.borrowWhySummary ── */

void ilsp_handle_workspace_execute_command(IronLsp_Server *s, struct yyjson_doc *doc,
                                           Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    const char *command = yyjson_get_str(yyjson_obj_get(params, "command"));
    yyjson_val *args = yyjson_obj_get(params, "arguments");
    const char *uri = yyjson_get_str(yyjson_arr_get(args, 0));
    yyjson_val *second = yyjson_arr_get(args, 1);

    Iron_Arena body_arena = iron_arena_create(4 * 1024);
    yyjson_alc alc = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = uri ? ilsp_open_document(s, uri) : NULL;
    char *json = NULL;
    if (d && command && strcmp(command, "iron.borrowWhy") == 0 && yyjson_is_uint(second)) {
        /* [uri, line, character]: the character, in the negotiated
         * encoding, picks the expression under the cursor (1-based byte
         * column, as `--why=file:line:col`); without it, the whole line. */
        uint32_t line = (uint32_t)yyjson_get_uint(second);
        yyjson_val *third = yyjson_arr_get(args, 2);
        uint32_t col = 0;
        if (yyjson_is_uint(third)) {
            size_t start = ilsp_document_position_to_byte(d, line, 0, s->position_encoding);
            size_t at = ilsp_document_position_to_byte(d, line, (uint32_t)yyjson_get_uint(third),
                                                       s->position_encoding);
            if (start < d->text_len && at >= start) col = (uint32_t)(at - start) + 1;
        }
        json = ilsp_facade_borrow_why(d, line + 1, col, NULL);
    }
    else if (d && command && strcmp(command, "iron.borrowWhySummary") == 0 &&
             yyjson_is_str(second))
        json = ilsp_facade_borrow_why(d, 0, 0, yyjson_get_str(second));

    yyjson_mut_val *result = NULL;
    yyjson_doc *parsed = json ? yyjson_read(json, strlen(json), 0) : NULL;
    if (parsed) result = yyjson_val_mut_copy(rd, yyjson_doc_get_root(parsed));
    if (!result) result = yyjson_mut_null(rd);
    enqueue_result(s, &body_arena, id_v, rd, result);
    if (parsed) yyjson_doc_free(parsed);
    free(json);
    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
}

/* ── textDocument/signatureHelp (Plan 04 Task 03) ─────────────────── */

void ilsp_handle_text_document_signature_help(IronLsp_Server *s,
                                                 struct yyjson_doc *doc,
                                                 Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;

    const char *uri = ilsp_nav_parse_uri(params);
    IronLsp_Position pos = {0};
    bool have_pos = ilsp_nav_parse_position(params, &pos);

    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = ilsp_open_document(s, uri);
    if (!d || !have_pos) {
        enqueue_result(s, &body_arena, id_v, rd, yyjson_mut_null(rd));
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena work_arena = iron_arena_create(64 * 1024);
    IronLsp_SignatureInfo *sigs = NULL;
    size_t n = 0;
    int active_sig = 0, active_param = 0;
    ilsp_facade_signature_help(s, d, pos, cancel, &work_arena,
                                 &sigs, &n, &active_sig, &active_param);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *result;
    if (n == 0) {
        /* Empty signatures -> still emit valid SignatureHelp shape
         * with an empty array so the client caches cleanly. */
        result = yyjson_mut_obj(rd);
        yyjson_mut_val *arr = yyjson_mut_arr(rd);
        yyjson_mut_obj_add_val(rd, result, "signatures", arr);
        yyjson_mut_obj_add_int(rd, result, "activeSignature", 0);
        yyjson_mut_obj_add_int(rd, result, "activeParameter", 0);
    } else {
        result = yyjson_mut_obj(rd);
        yyjson_mut_val *arr = yyjson_mut_arr(rd);
        for (size_t i = 0; i < n; i++) {
            yyjson_mut_val *so = yyjson_mut_obj(rd);
            yyjson_mut_obj_add_strcpy(rd, so, "label",
                sigs[i].label ? sigs[i].label : "");
            if (sigs[i].documentation) {
                yyjson_mut_obj_add_strcpy(rd, so, "documentation",
                    sigs[i].documentation);
            }
            yyjson_mut_val *pa = yyjson_mut_arr(rd);
            for (int k = 0; k < sigs[i].parameter_count; k++) {
                yyjson_mut_val *po = yyjson_mut_obj(rd);
                yyjson_mut_val *lab = yyjson_mut_arr(rd);
                yyjson_mut_arr_add_int(rd, lab,
                    sigs[i].parameter_offsets[k].start);
                yyjson_mut_arr_add_int(rd, lab,
                    sigs[i].parameter_offsets[k].end);
                yyjson_mut_obj_add_val(rd, po, "label", lab);
                yyjson_mut_arr_append(pa, po);
            }
            yyjson_mut_obj_add_val(rd, so, "parameters", pa);
            yyjson_mut_arr_append(arr, so);
        }
        yyjson_mut_obj_add_val(rd, result, "signatures", arr);
        yyjson_mut_obj_add_int(rd, result, "activeSignature", active_sig);
        yyjson_mut_obj_add_int(rd, result, "activeParameter", active_param);
    }
    enqueue_result(s, &body_arena, id_v, rd, result);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

/* ── workspace/symbol ─────────────────────────────────────────────── */

static yyjson_mut_val *ws_sym_to_json(yyjson_mut_doc *rd,
                                        const IronLsp_WorkspaceSymbol *ws) {
    yyjson_mut_val *o = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_strcpy(rd, o, "name", symbol_name(ws->name));
    yyjson_mut_obj_add_int   (rd, o, "kind", ws->kind);
    if (ws->container_name && *ws->container_name) {
        yyjson_mut_obj_add_strcpy(rd, o, "containerName", ws->container_name);
    }

    /* location: { uri, range } */
    yyjson_mut_val *loc = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_strcpy(rd, loc, "uri", ws->uri ? ws->uri : "");

    yyjson_mut_val *range = yyjson_mut_obj(rd);
    yyjson_mut_val *rs    = yyjson_mut_obj(rd);
    yyjson_mut_val *re    = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_uint(rd, rs, "line",      ws->range.start.line);
    yyjson_mut_obj_add_uint(rd, rs, "character", ws->range.start.character);
    yyjson_mut_obj_add_uint(rd, re, "line",      ws->range.end.line);
    yyjson_mut_obj_add_uint(rd, re, "character", ws->range.end.character);
    yyjson_mut_obj_add_val (rd, range, "start", rs);
    yyjson_mut_obj_add_val (rd, range, "end",   re);
    yyjson_mut_obj_add_val (rd, loc, "range", range);

    yyjson_mut_obj_add_val(rd, o, "location", loc);
    return o;
}

void ilsp_handle_workspace_symbol(IronLsp_Server *s,
                                    struct yyjson_doc *doc,
                                    Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");

    const char *query = "";
    if (params) {
        yyjson_val *q = yyjson_obj_get(params, "query");
        const char *qs = yyjson_get_str(q);
        if (qs) query = qs;
    }

    Iron_Arena    body_arena = iron_arena_create(8 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena                work_arena = iron_arena_create(64 * 1024);
    IronLsp_WorkspaceSymbol  *syms = NULL;
    size_t                    n    = 0;
    ilsp_facade_nav_workspace_symbol(s, query, cancel, &work_arena,
                                       &syms, &n);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *arr = yyjson_mut_arr(rd);
    for (size_t i = 0; i < n; i++) {
        syms[i].uri = ilsp_editor_uri(s, syms[i].uri, &work_arena);
        yyjson_mut_val *o = ws_sym_to_json(rd, &syms[i]);
        yyjson_mut_arr_append(arr, o);
    }
    enqueue_result(s, &body_arena, id_v, rd, arr);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

/* ── typeHierarchy handlers (Plan 05 Task 02, NAV-11, D-08) ─────── */

/* Convert a TypeHierarchyItem to JSON. The `data` field carries the
 * identity triple so clients can round-trip it back into super/
 * subtypes requests without the server rediscovering the AST. */
static yyjson_mut_val *type_hierarchy_item_to_json(
    yyjson_mut_doc                  *rd,
    const IronLsp_TypeHierarchyItem *it) {
    yyjson_mut_val *o = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_strcpy(rd, o, "name", symbol_name(it->name));
    yyjson_mut_obj_add_int   (rd, o, "kind", it->kind);
    /* Phase 11 PATCH-02 (Plan 11-02 Task 1): optional detail field per
     * LSP 3.17 spec. Only emitted for patch-method virtual entries
     * (NULL for pre-existing native subtypes). */
    if (it->detail) {
        yyjson_mut_obj_add_strcpy(rd, o, "detail", it->detail);
    }
    yyjson_mut_obj_add_strcpy(rd, o, "uri",  it->uri  ? it->uri  : "");

    yyjson_mut_val *range = yyjson_mut_obj(rd);
    yyjson_mut_val *rs    = yyjson_mut_obj(rd);
    yyjson_mut_val *re    = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_uint(rd, rs, "line",      it->range.start.line);
    yyjson_mut_obj_add_uint(rd, rs, "character", it->range.start.character);
    yyjson_mut_obj_add_uint(rd, re, "line",      it->range.end.line);
    yyjson_mut_obj_add_uint(rd, re, "character", it->range.end.character);
    yyjson_mut_obj_add_val(rd, range, "start", rs);
    yyjson_mut_obj_add_val(rd, range, "end",   re);
    yyjson_mut_obj_add_val(rd, o, "range", range);

    yyjson_mut_val *srange = yyjson_mut_obj(rd);
    yyjson_mut_val *ss     = yyjson_mut_obj(rd);
    yyjson_mut_val *se     = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_uint(rd, ss, "line",      it->selection_range.start.line);
    yyjson_mut_obj_add_uint(rd, ss, "character", it->selection_range.start.character);
    yyjson_mut_obj_add_uint(rd, se, "line",      it->selection_range.end.line);
    yyjson_mut_obj_add_uint(rd, se, "character", it->selection_range.end.character);
    yyjson_mut_obj_add_val(rd, srange, "start", ss);
    yyjson_mut_obj_add_val(rd, srange, "end",   se);
    yyjson_mut_obj_add_val(rd, o, "selectionRange", srange);

    /* data: embed the identity triple so clients echo it back to us
     * on follow-up super/subtypes calls without us re-walking. */
    yyjson_mut_val *data = yyjson_mut_obj(rd);
    yyjson_mut_obj_add_strcpy(rd, data, "canonical_path",
        it->triple.canonical_path ? it->triple.canonical_path : "");
    yyjson_mut_obj_add_strcpy(rd, data, "name_path",
        it->triple.name_path ? it->triple.name_path : "");
    yyjson_mut_obj_add_int   (rd, data, "kind", (int)it->triple.kind);
    yyjson_mut_obj_add_val(rd, o, "data", data);
    return o;
}

/* Extract the triple from params.item.data. On missing fields the
 * zeroed triple is returned (which all facade endpoints handle as a
 * "no results" case). The hash is recomputed defensively if absent
 * so clients that strip unknown fields still work. */
static IronLsp_SymbolId parse_item_triple(yyjson_val *item_obj) {
    IronLsp_SymbolId t = { .canonical_path = "", .name_path = "",
                            .kind = 0, .hash = 0 };
    if (!item_obj) return t;
    yyjson_val *data = yyjson_obj_get(item_obj, "data");
    if (!data) return t;
    yyjson_val *cp = yyjson_obj_get(data, "canonical_path");
    yyjson_val *np = yyjson_obj_get(data, "name_path");
    yyjson_val *kd = yyjson_obj_get(data, "kind");
    const char *path = yyjson_get_str(cp);
    const char *name = yyjson_get_str(np);
    if (!path || !name || !yyjson_is_int(kd)) return t;
    return ilsp_symbol_id_from_parts(path, name, (Iron_SymbolKind)yyjson_get_int(kd));
}

void ilsp_handle_text_document_prepare_type_hierarchy(
    IronLsp_Server *s, struct yyjson_doc *doc, Iron_Arena *arena) {
    (void)arena;
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;
    const char *uri = ilsp_nav_parse_uri(params);
    IronLsp_Position pos = {0};
    bool have_pos = ilsp_nav_parse_position(params, &pos);

    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    IronLsp_Document *d = ilsp_open_document(s, uri);
    if (!d || !have_pos) {
        enqueue_result(s, &body_arena, id_v, rd, yyjson_mut_null(rd));
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena work_arena = iron_arena_create(64 * 1024);
    IronLsp_TypeHierarchyItem *items = NULL;
    size_t n = 0;
    ilsp_facade_nav_prepare_type_hierarchy(s, d, pos, cancel,
                                             &work_arena, &items, &n);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *result;
    if (n == 0) {
        result = yyjson_mut_null(rd);
    } else {
        result = yyjson_mut_arr(rd);
        for (size_t i = 0; i < n; i++) {
            items[i].uri = ilsp_editor_uri(s, items[i].uri, &work_arena);
            yyjson_mut_arr_append(result,
                type_hierarchy_item_to_json(rd, &items[i]));
        }
    }
    enqueue_result(s, &body_arena, id_v, rd, result);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

typedef void (*th_resolver_t)(IronLsp_Server *,
                               IronLsp_SymbolId,
                               _Atomic bool *,
                               Iron_Arena *,
                               IronLsp_TypeHierarchyItem **,
                               size_t *);

static void handle_type_hierarchy_followup(IronLsp_Server *s,
                                             struct yyjson_doc *doc,
                                             th_resolver_t resolver) {
    if (!s || !doc) return;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    yyjson_val *id_v   = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    if (!params) return;
    yyjson_val *item_obj = yyjson_obj_get(params, "item");

    Iron_Arena    body_arena = iron_arena_create(4 * 1024);
    yyjson_alc    alc        = ilsp_json_alc(&body_arena);
    yyjson_mut_doc *rd        = yyjson_mut_doc_new(&alc);
    if (!rd) { iron_arena_free(&body_arena); return; }

    _Atomic bool *cancel = register_cancel(s, id_v);

    Iron_Arena work_arena = iron_arena_create(64 * 1024);
    IronLsp_SymbolId triple = parse_item_triple(item_obj);
    IronLsp_TypeHierarchyItem *items = NULL;
    size_t n = 0;
    resolver(s, triple, cancel, &work_arena, &items, &n);

    if (cancel && atomic_load(cancel)) {
        iron_arena_free(&work_arena);
        yyjson_mut_doc_free(rd);
        iron_arena_free(&body_arena);
        return;
    }

    yyjson_mut_val *arr = yyjson_mut_arr(rd);
    for (size_t i = 0; i < n; i++) {
        items[i].uri = ilsp_editor_uri(s, items[i].uri, &work_arena);
        yyjson_mut_arr_append(arr,
            type_hierarchy_item_to_json(rd, &items[i]));
    }
    enqueue_result(s, &body_arena, id_v, rd, arr);

    yyjson_mut_doc_free(rd);
    iron_arena_free(&body_arena);
    iron_arena_free(&work_arena);
}

void ilsp_handle_type_hierarchy_supertypes(
    IronLsp_Server *s, struct yyjson_doc *doc, Iron_Arena *arena) {
    (void)arena;
    handle_type_hierarchy_followup(s, doc,
        ilsp_facade_nav_type_hierarchy_supertypes);
}

void ilsp_handle_type_hierarchy_subtypes(
    IronLsp_Server *s, struct yyjson_doc *doc, Iron_Arena *arena) {
    (void)arena;
    handle_type_hierarchy_followup(s, doc,
        ilsp_facade_nav_type_hierarchy_subtypes);
}

void ilsp_handle_call_hierarchy(IronLsp_Server *server, yyjson_doc *request, Iron_Arena *arena) {
    yyjson_val *root = yyjson_doc_get_root(request);
    yyjson_val *id = yyjson_obj_get(root, "id");
    yyjson_alc alc = ilsp_json_alc(arena);
    yyjson_mut_doc *reply = yyjson_mut_doc_new(&alc);
    if (!reply) return;
    yyjson_mut_val *items = ilsp_call_hierarchy(server, yyjson_get_str(yyjson_obj_get(root, "method")),
        yyjson_obj_get(root, "params"), register_cancel(server, id), reply, arena);
    enqueue_result(server, arena, id, reply, items);
    yyjson_mut_doc_free(reply);
}

static void add_lens(yyjson_mut_doc *reply, yyjson_mut_val *lenses, IronLsp_Range range,
                     const char *title, const char *command, const char *uri, const char *test) {
    yyjson_mut_val *lens = yyjson_mut_obj(reply);
    ilsp_nav_attach_range(reply, lens, "range", range);
    yyjson_mut_val *cmd = yyjson_mut_obj_add_obj(reply, lens, "command");
    yyjson_mut_obj_add_str(reply, cmd, "command", command);
    yyjson_mut_obj_add_str(reply, cmd, "title", title);
    yyjson_mut_val *args = yyjson_mut_obj_add_arr(reply, cmd, "arguments");
    yyjson_mut_arr_add_strcpy(reply, args, uri);
    if (test) yyjson_mut_arr_add_strcpy(reply, args, test);
    yyjson_mut_arr_append(lenses, lens);
}

void ilsp_handle_code_lens(IronLsp_Server *s, yyjson_doc *request, Iron_Arena *arena) {
    yyjson_val *root = yyjson_doc_get_root(request);
    const char *uri = ilsp_nav_parse_uri(yyjson_obj_get(root, "params"));
    IronLsp_IndexEntry *entry = ilsp_workspace_index_lookup(s->workspace_index, uri);
    yyjson_alc alc = ilsp_json_alc(arena);
    yyjson_mut_doc *reply = yyjson_mut_doc_new(&alc);
    if (!reply) return;
    yyjson_mut_val *lenses = yyjson_mut_arr(reply);
    Iron_Program *program = entry ? entry->program : NULL;
    for (int i = 0; program && i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_FUNC_DECL || !decl->span.filename ||
            strcmp(decl->span.filename, entry->canonical_path) != 0) continue;
        Iron_FuncDecl *fn = (Iron_FuncDecl *)decl;
        if (fn->is_test) {
            Iron_Span span = fn->span;
            span.end_line = span.line;
            span.end_col = span.col + 3;
            IronLsp_Range range = ilsp_nav_entry_span_to_range(entry, span, s->position_encoding);
            add_lens(reply, lenses, range, "Run Test", "iron.runTest", uri, fn->test_name);
            add_lens(reply, lenses, range, "Debug Test", "iron.debugTest", uri, fn->test_name);
        } else if (fn->name && strcmp(fn->name, "main") == 0 && fn->body) {
            Iron_Span span = ilsp_nav_entry_decl_name_span(entry, decl);
            IronLsp_Range range = ilsp_nav_entry_span_to_range(entry, span, s->position_encoding);
            add_lens(reply, lenses, range, "Run", "iron.runFile", uri, NULL);
            add_lens(reply, lenses, range, "Debug", "iron.debugFile", uri, NULL);
        }
    }
    enqueue_result(s, arena, yyjson_obj_get(root, "id"), reply, lenses);
    yyjson_mut_doc_free(reply);
}

/* A module may match a whole directory. Only a unique source has one
 * document-link target. Use the same component matching as the resolver. */
static const char *module_target(const char *name, const char *root, char **paths, size_t count,
                                 Iron_Arena *arena) {
    if (iron_is_stdlib_module(name)) {
        char *base = iron_stdlib_lib_dir();
        if (!base) return NULL;
        size_t n = strlen(base) + strlen(name) + sizeof("/stdlib/.iron");
        char *path = iron_arena_alloc(arena, n, 1);
        if (path) snprintf(path, n, "%s/stdlib/%s.iron", base, name);
        free(base);
        struct stat st;
        return path && stat(path, &st) == 0 && S_ISREG(st.st_mode) ? path : NULL;
    }
    if (!root) return NULL;
    size_t prefix = strlen(root);
    const char *found = NULL;
    for (size_t i = 0; i < count; i++) {
        const char *path = paths[i];
        if (!path || strncmp(path, root, prefix) != 0 ||
            (strncmp(path + prefix, "/src/", 5) && strncmp(path + prefix, "/vendor/", 8))) continue;
        if (!iron_file_matches_module(path, name, root)) continue;
        if (found) return NULL;
        found = path;
    }
    return found;
}

void ilsp_handle_document_link(IronLsp_Server *s, yyjson_doc *request, Iron_Arena *arena) {
    yyjson_val *root = yyjson_doc_get_root(request);
    const char *uri = ilsp_nav_parse_uri(yyjson_obj_get(root, "params"));
    IronLsp_IndexEntry *entry = ilsp_workspace_index_lookup(s->workspace_index, uri);
    yyjson_alc alc = ilsp_json_alc(arena);
    yyjson_mut_doc *reply = yyjson_mut_doc_new(&alc);
    if (!reply) return;
    yyjson_mut_val *links = yyjson_mut_arr(reply);
    Iron_Program *program = entry ? entry->program : NULL;
    size_t count = 0;
    char **paths = NULL;
    char package[PATH_MAX];
    bool in_package = entry && ilsp_package_source_root(entry->canonical_path, package, sizeof(package));
    for (int i = 0; program && i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_IMPORT_DECL || !decl->span.filename ||
            strcmp(decl->span.filename, entry->canonical_path) != 0) continue;
        Iron_ImportDecl *imp = (Iron_ImportDecl *)decl;
        if (!imp->path) continue;
        if (!paths && in_package && !iron_is_stdlib_module(imp->path))
            paths = ilsp_workspace_index_snapshot_paths(s->workspace_index, &count);
        const char *path = module_target(imp->path, in_package ? package : NULL, paths, count, arena);
        if (!path) continue;
        yyjson_mut_val *link = yyjson_mut_obj(reply);
        ilsp_nav_attach_range(reply, link, "range",
            ilsp_nav_entry_span_to_range(entry, imp->path_span, s->position_encoding));
        const char *target = ilsp_nav_path_to_uri(path, arena);
        yyjson_mut_obj_add_strcpy(reply, link, "target", ilsp_editor_uri(s, target, arena));
        yyjson_mut_arr_append(links, link);
    }
    for (size_t i = 0; i < count; i++) free(paths[i]);
    free(paths);
    enqueue_result(s, arena, yyjson_obj_get(root, "id"), reply, links);
    yyjson_mut_doc_free(reply);
}
