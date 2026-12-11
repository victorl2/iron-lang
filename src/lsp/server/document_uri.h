#ifndef IRON_LSP_SERVER_DOCUMENT_URI_H
#define IRON_LSP_SERVER_DOCUMENT_URI_H

#include "lsp/server/server.h"
#include "util/arena.h"

/* Dispatcher thread only. A non-file URI remains opaque. */
const char *ilsp_document_key(const char *uri, Iron_Arena *arena);
IronLsp_Document *ilsp_open_document(IronLsp_Server *server, const char *uri);
/* Translate a canonical file URI to the editor's document or workspace URI. */
const char *ilsp_editor_uri(IronLsp_Server *server, const char *uri, Iron_Arena *arena);

#endif
