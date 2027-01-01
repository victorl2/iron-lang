#ifndef IRON_LIBRARY_H
#define IRON_LIBRARY_H

#include "lexer/lexer.h"
#include "parser/ast.h"
#include "diagnostics/diagnostics.h"

/* Check the source signatures exported by a library before generic expansion. */
void iron_check_library_signatures(Iron_Program *prog, Iron_Arena *arena, Iron_DiagList *diags);

/* Refuse the types whose use a stub cannot describe yet: Channel, Mutex and
 * RWLock in the library's own source. */
void iron_check_library_tokens(const Iron_Token *tokens, int count, Iron_Arena *arena,
                               Iron_DiagList *diags);

/* Inferred types become part of the signature when the stub is written. */
void iron_check_library_globals(Iron_Program *prog, Iron_Arena *arena, Iron_DiagList *diags);

#endif
