#ifndef IRON_MATCH_VALUE_H
#define IRON_MATCH_VALUE_H

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

/* Rewrites every `match` that gives a value (IRON_NODE_MATCH_EXPR, manual
 * 4.7.1) into the statement match that stores each arm's value, before name
 * resolution. No later pass sees a match expression; one that cannot be
 * rewritten is reported (E0397 to E0399) and left in place. Each call
 * handles the declarations added since the last one (generic instances),
 * and a function keeps the form it was written in for the instances that
 * are printed from it (Iron_FuncDecl.source_body). See match_value.c. */
void iron_match_value_lower(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

/* Appends the diagnostics of `from` to `to`. The analyzer keeps this pass's
 * diagnostics apart while it repeats name resolution and type checking for
 * generic instances, which drops the diagnostics of the round before. */
void iron_match_value_flush(Iron_DiagList *from, Iron_DiagList *to, Iron_Arena *arena);

/* Rewrites the diagnostics from index `first` on that name a hidden binding
 * (`__match_N`), which the program never wrote: they say "the value of this
 * match" instead. */
void iron_match_value_present(Iron_DiagList *diags, Iron_Arena *arena, int first);

#endif
