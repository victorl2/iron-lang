#include "lsp/facade/nav/call_hierarchy.h"
#include "lsp/facade/compile.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/facade/nav/node_at.h"
#include "lsp/server/document_uri.h"
#include "analyzer/scope.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

static const char *callable_name(const Iron_Node *node) {
    if (node && node->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)node)->name;
    if (node && node->kind == IRON_NODE_METHOD_DECL) return ((const Iron_MethodDecl *)node)->method_name;
    return NULL;
}

typedef struct {
    IronLsp_Server *server;
    yyjson_mut_doc *reply;
    yyjson_mut_val *result;
    Iron_Arena *arena;
    IronLsp_IndexEntry *source;
    Iron_Program *program;
    IronLsp_Document document;
    Iron_Node *selected;
    const char *selected_name;
    Iron_Node *caller;
    bool incoming;
    struct { Iron_Node *key; yyjson_mut_val *value; } *groups;
} CallQuery;

static yyjson_mut_val *call_item(CallQuery *q, Iron_Node *decl) {
    const char *name = callable_name(decl);
    if (!name || !decl->span.filename) return NULL;
    IronLsp_IndexEntry *owner = ilsp_workspace_index_lookup(q->server->workspace_index, decl->span.filename);
    if (!owner) return NULL;
    yyjson_mut_doc *d = q->reply;
    yyjson_mut_val *item = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, item, "name", name);
    yyjson_mut_obj_add_int(d, item, "kind", decl->kind == IRON_NODE_METHOD_DECL ? 6 : 12);
    const char *uri = ilsp_nav_path_to_uri(owner->canonical_path, q->arena);
    yyjson_mut_obj_add_strcpy(d, item, "uri", ilsp_editor_uri(q->server, uri, q->arena));
    IronLsp_PositionEncoding enc = q->server->position_encoding;
    ilsp_nav_attach_range(d, item, "range", ilsp_nav_entry_span_to_range(owner, decl->span, enc));
    Iron_Span selection = ilsp_nav_entry_decl_name_span(owner, decl);
    ilsp_nav_attach_range(d, item, "selectionRange", ilsp_nav_entry_span_to_range(owner, selection, enc));
    yyjson_mut_val *data = yyjson_mut_obj_add_obj(d, item, "data");
    yyjson_mut_obj_add_uint(d, data, "line", decl->span.line);
    yyjson_mut_obj_add_uint(d, data, "column", decl->span.col);
    return item;
}

static bool same_decl(const Iron_Node *a, const Iron_Node *b) {
    return a == b || (a->kind == b->kind && a->span.line == b->span.line &&
        a->span.col == b->span.col && a->span.filename && b->span.filename &&
        strcmp(a->span.filename, b->span.filename) == 0 &&
        strcmp(callable_name(a), callable_name(b)) == 0);
}

static Iron_Node *resolved_callee(CallQuery *q, Iron_Node *node) {
    if (node->kind == IRON_NODE_METHOD_CALL)
        return ilsp_nav_member_decl(q->program, node, q->arena);
    if (node->kind == IRON_NODE_CALL) node = ((Iron_CallExpr *)node)->callee;
    if (!node || node->kind != IRON_NODE_IDENT) return NULL;
    Iron_Symbol *sym = ((Iron_Ident *)node)->resolved_sym;
    return sym ? sym->decl_node : NULL;
}

static bool visit_call(Iron_Visitor *v, Iron_Node *node) {
    if (node->kind != IRON_NODE_CALL && node->kind != IRON_NODE_METHOD_CALL) return true;
    CallQuery *q = v->ctx;
    if (q->incoming && node->kind == IRON_NODE_METHOD_CALL) {
        const char *name = ((Iron_MethodCallExpr *)node)->method;
        if (!name || strcmp(name, q->selected_name) != 0) return true;
    }
    Iron_Node *callee = resolved_callee(q, node);
    if (!callable_name(callee) || (q->incoming && !same_decl(q->selected, callee))) return true;
    Iron_Span site;
    if (node->kind == IRON_NODE_CALL) {
        site = ((Iron_CallExpr *)node)->callee->span;
    } else {
        Iron_MethodCallExpr *call = (Iron_MethodCallExpr *)node;
        size_t off = ilsp_nav_member_offset(&q->document, call->object, call->method);
        if (off == SIZE_MAX) return true;
        uint32_t line = ilsp_line_of_byte(&q->source->line_idx, off);
        site = node->span;
        site.line = site.end_line = line + 1;
        site.col = 1 + off - ilsp_byte_of_line(&q->source->line_idx, line);
        site.end_col = site.col + strlen(call->method) - 1;
    }
    Iron_Node *other = q->incoming ? q->caller : callee;
    yyjson_mut_val *ranges = hmget(q->groups, other);
    if (!ranges) {
        yyjson_mut_val *item = call_item(q, other);
        if (!item) return true;
        yyjson_mut_val *edge = yyjson_mut_obj(q->reply);
        yyjson_mut_obj_add_val(q->reply, edge, q->incoming ? "from" : "to", item);
        ranges = yyjson_mut_obj_add_arr(q->reply, edge, "fromRanges");
        yyjson_mut_arr_append(q->result, edge);
        hmput(q->groups, other, ranges);
    }
    IronLsp_Range range = ilsp_nav_entry_span_to_range(q->source, site, q->server->position_encoding);
    yyjson_mut_arr_append(ranges, ilsp_nav_json_range(q->reply, range));
    return true;
}

static void set_source(CallQuery *q, IronLsp_IndexEntry *e) {
    q->source = e;
    q->document.uri = e->canonical_path;
    q->document.text = e->source_bytes;
    q->document.text_len = e->source_len;
    q->document.line_idx = e->line_idx;
}

/* A spelling in a comment or declaration is not a call. For a static
 * method, a call on a different concrete type declared in this file
 * cannot reach it either. Leave unresolved receivers to the checker. */
typedef struct {
    Iron_Program *program;
    const char *name;
    const char *static_owner;
    bool found;
} CallProbe;

static bool probe_call(Iron_Visitor *v, Iron_Node *node) {
    CallProbe *p = v->ctx;
    if (p->found) return false;
    if (node->kind == IRON_NODE_CALL) {
        Iron_Node *to = ((Iron_CallExpr *)node)->callee;
        if (to && to->kind == IRON_NODE_IDENT) {
            const char *name = ((Iron_Ident *)to)->name;
            p->found = name && strcmp(name, p->name) == 0;
        }
    } else if (node->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *call = (Iron_MethodCallExpr *)node;
        if (!call->method || strcmp(call->method, p->name)) return true;
        if (p->static_owner && call->object && call->object->kind == IRON_NODE_IDENT) {
            const char *receiver = ((Iron_Ident *)call->object)->name;
            if (receiver && strcmp(receiver, p->static_owner)) {
                Iron_Node *type = ilsp_nav_find_type_decl(p->program, receiver);
                if (type && type->kind == IRON_NODE_OBJECT_DECL &&
                    !((Iron_ObjectDecl *)type)->extends_name) return true;
            }
        }
        p->found = true;
    }
    return !p->found;
}

static bool may_call(const IronLsp_IndexEntry *entry, const Iron_Node *target) {
    CallProbe probe = {.program = entry->program, .name = callable_name(target)};
    if (target->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)target)->is_static)
        probe.static_owner = ((const Iron_MethodDecl *)target)->type_name;
    Iron_Visitor visitor = {.ctx = &probe, .visit_node = probe_call };
    for (int i = 0; i < entry->program->decl_count && !probe.found; i++) {
        Iron_Node *d = entry->program->decls[i];
        if (callable_name(d) && d->span.filename && !strcmp(d->span.filename, entry->canonical_path))
            iron_ast_walk_source(d, &visitor);
    }
    return probe.found;
}

static Iron_Node *item_declaration(IronLsp_IndexEntry *entry, Iron_Program *program, yyjson_val *item) {
    const char *name = yyjson_get_str(yyjson_obj_get(item, "name"));
    yyjson_val *data = yyjson_obj_get(item, "data");
    uint64_t line = yyjson_get_uint(yyjson_obj_get(data, "line"));
    uint64_t col = yyjson_get_uint(yyjson_obj_get(data, "column"));
    for (int i = 0; name && i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        const char *candidate = callable_name(decl);
        if (candidate && decl->span.line == line && decl->span.col == col &&
            decl->span.filename && strcmp(decl->span.filename, entry->canonical_path) == 0 &&
            strcmp(candidate, name) == 0) return decl;
    }
    return NULL;
}

yyjson_mut_val *ilsp_call_hierarchy(IronLsp_Server *server, const char *method, yyjson_val *params,
                                    _Atomic bool *cancel, yyjson_mut_doc *reply, Iron_Arena *arena) {
    CallQuery q = { .server = server, .reply = reply, .arena = arena, .result = yyjson_mut_arr(reply) };
    bool prepare = strcmp(method, "textDocument/prepareCallHierarchy") == 0;
    yyjson_val *item = yyjson_obj_get(params, "item");
    const char *uri = prepare ? ilsp_nav_parse_uri(params) : yyjson_get_str(yyjson_obj_get(item, "uri"));
    IronLsp_WorkspaceIndex *wi = server->workspace_index;
    IronLsp_IndexEntry *entry = uri ? ilsp_workspace_index_lookup(wi, uri) : NULL;
    if (!entry || !entry->program) return q.result;
    set_source(&q, entry);
    if (prepare) {
        IronLsp_Position pos;
        if (!ilsp_nav_parse_position(params, &pos)) return q.result;
        Iron_Node *decl = ilsp_nav_node_at(&q.document, entry->program, pos, server->position_encoding);
        if (decl && !callable_name(decl)) {
            q.program = ilsp_facade_checked_program(server, entry->canonical_path, entry->source_bytes,
                                                    entry->source_len, cancel, arena);
            if (!q.program) return q.result;
            decl = ilsp_nav_node_at(&q.document, q.program, pos, server->position_encoding);
            if (decl) decl = resolved_callee(&q, decl);
        }
        yyjson_mut_val *prepared = call_item(&q, decl);
        if (prepared) yyjson_mut_arr_append(q.result, prepared);
        return q.result;
    }
    q.program = ilsp_facade_checked_program(server, entry->canonical_path, entry->source_bytes,
                                            entry->source_len, cancel, arena);
    if (!q.program) return q.result;
    q.selected = item_declaration(entry, q.program, item);
    if (!q.selected) return q.result;
    q.selected_name = callable_name(q.selected);
    Iron_Visitor visitor = { .ctx = &q, .visit_node = visit_call };
    q.incoming = strcmp(method, "callHierarchy/incomingCalls") == 0;
    if (q.incoming) {
        Iron_Program *selected_program = q.program;
        size_t n = 0;
        char **paths = ilsp_workspace_index_snapshot_paths(wi, &n);
        for (size_t i = 0; i < n; i++) {
            IronLsp_IndexEntry *e = ilsp_workspace_index_lookup(wi, paths[i]);
            free(paths[i]);
            if (!e || (cancel && atomic_load(cancel)) || !strstr(e->source_bytes, q.selected_name) ||
                (e != entry && !may_call(e, q.selected))) continue;
            Iron_Arena candidate = iron_arena_create(1024);
            Iron_Program *p = e == entry ? selected_program :
                ilsp_facade_checked_program(server, e->canonical_path, e->source_bytes,
                                            e->source_len, cancel, &candidate);
            q.program = p;
            set_source(&q, e);
            for (int j = 0; p && j < p->decl_count; j++) {
                q.caller = p->decls[j];
                if (callable_name(q.caller) && q.caller->span.filename &&
                    strcmp(q.caller->span.filename, e->canonical_path) == 0)
                    iron_ast_walk_source(q.caller, &visitor);
            }
            hmfree(q.groups);
            iron_arena_free(&candidate);
        }
        free(paths);
    } else {
        q.caller = q.selected;
        iron_ast_walk_source(q.selected, &visitor);
    }
    hmfree(q.groups);
    return q.result;
}
