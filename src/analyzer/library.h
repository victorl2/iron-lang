#ifndef IRON_LIBRARY_H
#define IRON_LIBRARY_H

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"

/* Check the source signatures exported by a library before generic expansion. */
void iron_check_library_signatures(Iron_Program *prog, Iron_Arena *arena, Iron_DiagList *diags);

/* Inferred types become part of the signature when the stub is written. */
void iron_check_library_globals(Iron_Program *prog, Iron_Arena *arena, Iron_DiagList *diags);

#endif
