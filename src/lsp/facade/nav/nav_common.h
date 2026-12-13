#ifndef IRON_LSP_FACADE_NAV_COMMON_H
#define IRON_LSP_FACADE_NAV_COMMON_H

/* Phase 3 Plan 03 Task 02 -- shared helpers for the NAV facade TUs.
 *
 * Every facade/nav endpoint TU needs:
 *   1. Parse LSP `Position` out of the JSON params.
 *   2. Resolve the document's canonical-path form of a file:// URI
 *      (for workspace_index lookups when the target is a closed file).
 *   3. Build a LocationLink object (with fallback to Location when the
 *      client did not advertise definitionLinkSupport).
 *   4. Convert an Iron_Span from any file to an LSP Range by materialising
 *      a transient IronLsp_Document-alike with the file's text + line
 *      index. In Plan 03 all targets are either (a) the current open
 *      document or (b) a workspace-index entry — both already carry a
 *      line index.
 *
 * The helpers are intentionally header-only where possible so the
 * NAV TUs don't add another translation unit per endpoint. */

#include "lsp/facade/types.h"          /* IronLsp_Position, Range, Encoding */
#include "lsp/store/document.h"        /* IronLsp_Document */
#include "lsp/store/line_index.h"      /* IronLsp_LineIndex */
#include "lsp/store/workspace_index.h" /* IronLsp_IndexEntry */
#include "diagnostics/diagnostics.h"   /* Iron_Span */
#include "parser/ast.h"                /* Iron_Program, Iron_Node */
#include "util/arena.h"
#include "vendor/yyjson/yyjson.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── LocationLink ─────────────────────────────────────────────────── */

typedef struct IronLsp_LocationLink {
    IronLsp_Range  origin_selection_range;
    const char    *target_uri;              /* arena-owned */
    IronLsp_Range  target_range;
    IronLsp_Range  target_selection_range;
} IronLsp_LocationLink;

/* ── JSON parameter parsing ──────────────────────────────────────── */

/* Extract { line, character } from `params.position`. Returns true on
 * success. On failure `*out` is unchanged. */
bool ilsp_nav_parse_position(yyjson_val *params, IronLsp_Position *out);

/* Extract the `params.textDocument.uri` string. Returns NULL if absent. */
const char *ilsp_nav_parse_uri(yyjson_val *params);

/* Stringify a JSON-RPC id (int / uint / str / null). malloc'd; caller
 * frees. NULL is returned only for a NULL/null id. */
char *ilsp_nav_stringify_id(yyjson_val *id);

/* ── Span -> Range over any file ─────────────────────────────────── */

/* Convert an Iron_Span to an LSP Range using the given text + line
 * index + encoding. This is the cross-file analogue of
 * ilsp_span_to_lsp_range (which takes a full IronLsp_Document). */
IronLsp_Range ilsp_nav_span_to_range_via_lineidx(
    Iron_Span                       span,
    const char                     *text,
    size_t                          text_len,
    const IronLsp_LineIndex        *idx,
    IronLsp_PositionEncoding        enc);

/* Given a workspace-index entry (closed-file snapshot), convert an
 * Iron_Span to an LSP Range using the entry's line index + source. */
IronLsp_Range ilsp_nav_entry_span_to_range(
    const IronLsp_IndexEntry       *entry,
    Iron_Span                       span,
    IronLsp_PositionEncoding        enc);

yyjson_mut_val *ilsp_nav_json_range(yyjson_mut_doc *doc, IronLsp_Range range);
void ilsp_nav_attach_range(yyjson_mut_doc *doc, yyjson_mut_val *parent,
                           const char *key, IronLsp_Range range);
size_t ilsp_nav_member_offset(const IronLsp_Document *doc, const Iron_Node *object,
                              const char *name);

/* ── URI / path helpers ──────────────────────────────────────────── */

/* Turn a canonical filesystem path into a file:// URI (arena-allocated). */
const char *ilsp_nav_path_to_uri(const char *canonical_path, Iron_Arena *arena);

/* Turn a file:// URI into a canonical path. Returns arena-owned string,
 * or NULL on malformed input. Does NOT call realpath(3) -- callers that
 * need realpath normalization should invoke it separately. */
const char *ilsp_nav_uri_to_path(const char *uri, Iron_Arena *arena);

bool ilsp_nav_same_file(const char *filename, const char *document_uri, Iron_Arena *arena);

/* Phase 10 D-08: stdlib path predicate. Promoted from
 * src/lsp/facade/edit/rename/apply.c so the visibility gate
 * (visibility.c) shares the same definition. Returns true when
 * `canonical_path` begins with the "stdlib://" sentinel scheme used
 * by stdlib_cache. NULL/empty -> false. */
bool ilsp_nav_path_is_stdlib(const char *canonical_path);

/* The declaration a member or type reference names, looked up in the
 * program's own and prelude declarations:
 *   - IRON_NODE_METHOD_CALL: the method (METHOD_DECL, or an interface's
 *     signature); NULL for a compiler builtin such as Map.put.
 *   - IRON_NODE_FIELD_ACCESS: the object's FIELD, or an ENUM_VARIANT for
 *     `Color.Red`.
 *   - IRON_NODE_ENUM_CONSTRUCT: the ENUM_VARIANT (`Shape.Circle(r)`).
 *   - IRON_NODE_TYPE_ANNOTATION: the OBJECT / ENUM / INTERFACE decl.
 * NULL for any other node or when nothing matches. */
typedef struct IronLsp_DeclIndex IronLsp_DeclIndex;
IronLsp_DeclIndex *ilsp_nav_index_decls(const Iron_Program *program, Iron_Arena *arena);
Iron_Node *ilsp_nav_indexed_member_decl(const Iron_Program *program, Iron_Node *n,
                                        Iron_Arena *arena, IronLsp_DeclIndex *index);
Iron_Node *ilsp_nav_member_decl(const Iron_Program *program, Iron_Node *n,
                                Iron_Arena *arena);
Iron_Node *ilsp_nav_find_type_decl(const Iron_Program *program, const char *name);

/* True when `decl` is a type, top-level function or global of a library
 * module that no file of the program's package imports (http under
 * `import websocket` alone, #1547): the checker resolves no name to it
 * (E0200 / E0202 / E0254, manual 5.9). Reads this thread's record of the
 * library's files, as ilsp_vis_library_private does (visibility.h). */
bool ilsp_nav_unimported(const Iron_Program *program, const Iron_Node *decl);

/* As ilsp_nav_unimported, for every declaration of the file `file`. */
bool ilsp_nav_file_unimported(const Iron_Program *program, const char *file);

/* The span of a declaration's own name (`area` in `func area(...)`, `x`
 * in `val x: Int`), found in `text`, the source of the declaration's
 * file, on the line its span starts; the whole declaration span when
 * the name is not there. Rename edits and reference results point at
 * this, not at the whole declaration. */
/* The symbol identifiers resolve to when they name `decl` (a function,
 * type, field, parameter, binding...), found through any use of it in
 * the program's declarations; NULL when nothing uses it. */
struct Iron_Symbol *ilsp_nav_symbol_of_decl(const Iron_Program *program,
                                            const Iron_Node *decl);

Iron_Span ilsp_nav_decl_name_span(const Iron_Node *decl, const char *text,
                                  size_t text_len);

Iron_Span ilsp_nav_entry_decl_name_span(const IronLsp_IndexEntry *entry, const Iron_Node *decl);

/* ── Names in a document and what they name ──────────────────────── */

/* One written name in the document: a use (`total`, the `x` of `p.x`,
 * the `get` of `p.get()`, `Shape` and `Circle` in `Shape.Circle(r)`, a
 * type name) or a declaration's own name. Two occurrences name the same
 * thing when their (decl, name) pairs are equal: `decl` is the
 * declaration node (a `for` statement or a match pattern for the names
 * they bind, the `val` for each name of a destructuring), `name` the
 * name written. */
typedef struct {
    Iron_Span        span;      /* the name only, 1-based, one line */
    const Iron_Node *decl;
    const char      *name;
    bool             is_decl;   /* the declaration's own name */
    bool             is_write;  /* declaration or assignment target */
} IronLsp_NameOcc;

/* Every name in the document's own declarations (not the prelude's),
 * deduplicated by position, in walk order. Arena-allocated. */
IronLsp_NameOcc *ilsp_nav_name_occurrences(const IronLsp_Document *doc,
                                           const Iron_Program     *program,
                                           Iron_Arena             *arena,
                                           size_t                 *out_n);

/* The occurrence whose name holds `pos` (or ends right before it), or
 * NULL. */
const IronLsp_NameOcc *ilsp_nav_occurrence_at(const IronLsp_NameOcc   *occs,
                                              size_t                   n,
                                              const IronLsp_Document  *doc,
                                              IronLsp_Position         pos,
                                              IronLsp_PositionEncoding enc);

/* True when `a` and `b` name the same thing. */
bool ilsp_nav_occ_same(const IronLsp_NameOcc *a, const Iron_Node *decl, const char *name);

/* ── LocationLink -> JSON ────────────────────────────────────────── */

/* Build a JSON object for a single LocationLink. When
 * `client_supports_link` is false, emits the legacy Location shape
 * `{ uri, range }` using target_range instead. */
yyjson_mut_val *ilsp_nav_build_location_link_json(
    yyjson_mut_doc             *doc,
    const IronLsp_LocationLink *link,
    bool                        client_supports_link);

/* Build an array of LocationLinks (or Locations on fallback). */
yyjson_mut_val *ilsp_nav_build_location_link_array(
    yyjson_mut_doc                  *doc,
    const IronLsp_LocationLink      *links,
    size_t                           n,
    bool                             client_supports_link);

/* ── Response envelope ───────────────────────────────────────────── */

/* Build a full `{ jsonrpc, id, result }` response body where `result`
 * is the provided value. Caller passes an arena-bound doc. */
yyjson_mut_val *ilsp_nav_wrap_response(yyjson_mut_doc   *doc,
                                        yyjson_val       *request_id,
                                        yyjson_mut_val   *result_val);

#ifdef __cplusplus
}
#endif

#endif /* IRON_LSP_FACADE_NAV_COMMON_H */
