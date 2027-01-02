#ifndef IRON_HIR_TO_LIR_H
#define IRON_HIR_TO_LIR_H

#include <stdio.h>
#include "hir/hir.h"
#include "lir/lir.h"
#include "parser/ast.h"
#include "analyzer/scope.h"

/* Convert HIR module to LIR module with SSA construction.
 * program is needed for type declarations (objects, interfaces, enums, externs).
 * global_scope is used for scope resolution during type lowering.
 * lir_arena: arena that will own the resulting LIR module.
 * diags: diagnostic list for error reporting.
 *
 * Returns a valid IronLIR_Module* on success, or NULL on fatal error.
 * The returned module has passed iron_lir_verify() internally. */
/* A copy made to keep an argument the caller was about to drop is a move
 * (#2034, lir/keep_move.c): on in optimized builds, off by default and in
 * every other caller of iron_hir_to_lir. `report`, when not NULL, gets a
 * line per call changed, and with `explain` a line per copy and per call
 * left as it is, with the reason. */
void iron_hir_to_lir_set_keep_move(bool on, FILE *report, bool explain);

/* --check-overflow (#3613): integer operators written in the program are
 * marked overflow_checked. Off by default. */
void iron_hir_to_lir_set_check_overflow(bool on);

/* Has the end of a value of this type work to do (a String, a list, a
 * handle, a `drop` block)? A part read out of such a value that has no name
 * is copied, and its `copy` block runs; out of any other it is moved. The
 * analyzer asks here, so that it sees the copies that are made (#4126). */
bool iron_hir_to_lir_type_owns(const Iron_Type *t, const Iron_Program *program);

IronLIR_Module *iron_hir_to_lir(IronHIR_Module *hir, Iron_Program *program,
                                Iron_Scope *global_scope,
                                Iron_Arena *lir_arena, Iron_DiagList *diags);

#endif /* IRON_HIR_TO_LIR_H */
