#ifndef IRON_LSP_CALL_HIERARCHY_H
#define IRON_LSP_CALL_HIERARCHY_H

#include "lsp/server/server.h"
#include "lsp/transport/json.h"

yyjson_mut_val *ilsp_call_hierarchy(IronLsp_Server *server, const char *method, yyjson_val *params,
                                    _Atomic bool *cancel, yyjson_mut_doc *reply, Iron_Arena *arena);

#endif
