#include "lsp/server/document_uri.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/store/document.h"
#include "lsp/store/workspace.h"
#include "lsp/store/workspace_index.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

const char *ilsp_document_key(const char *uri, Iron_Arena *arena) {
    if (!uri || strncmp(uri, "file://", 7) != 0) return uri;
    char *path = ilsp_workspace_path_from_uri(uri);
    char *canonical = ilsp_workspace_canonical_path(path);
    const char *key = ilsp_nav_path_to_uri(canonical, arena);
    free(canonical);
    free(path);
    return key;
}

IronLsp_Document *ilsp_open_document(IronLsp_Server *server, const char *uri) {
    if (!uri || !server || !server->documents) return NULL;
    ptrdiff_t i = shgeti(server->documents, uri);
    if (i < 0) {
        Iron_Arena arena = iron_arena_create(1024);
        const char *key = ilsp_document_key(uri, &arena);
        if (key) i = shgeti(server->documents, key);
        iron_arena_free(&arena);
    }
    return i < 0 ? NULL : server->documents[i].value;
}

const char *ilsp_editor_uri(IronLsp_Server *server, const char *uri, Iron_Arena *arena) {
    if (!uri) return "";
    if (server->documents) {
        ptrdiff_t i = shgeti(server->documents, uri);
        if (i >= 0 && server->documents[i].value->editor_uri)
            return server->documents[i].value->editor_uri;
    }
    if (strncmp(uri, "file://", 7) != 0) return uri;
    const char *path = ilsp_nav_uri_to_path(uri, arena);
    const IronLsp_WorkspaceFolder *folder = ilsp_workspace_folder_for(server->workspace_index, path);
    if (!folder || !folder->uri) return uri;
    const char *root = ilsp_nav_path_to_uri(folder->path, arena);
    if (!root) return uri;
    size_t n = strlen(root);
    while (n > 7 && root[n - 1] == '/') n--;
    if (strncmp(uri, root, n) != 0 || (uri[n] && uri[n] != '/')) return uri;

    size_t prefix = strlen(folder->uri);
    while (prefix > 7 && folder->uri[prefix - 1] == '/') prefix--;
    char *out = iron_arena_alloc(arena, prefix + strlen(uri + n) + 1, 1);
    if (!out) return uri;
    memcpy(out, folder->uri, prefix);
    strcpy(out + prefix, uri + n);
    return out;
}
