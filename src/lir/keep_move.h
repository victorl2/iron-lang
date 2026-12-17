#ifndef IRON_LIR_KEEP_MOVE_H
#define IRON_LIR_KEEP_MOVE_H

/* A copy made to keep an argument the caller was about to drop is a move
 * (#2034). See keep_move.c and docs/dev/KEEP-MOVE.md. */

#include "lir/lir.h"
#include "parser/ast.h"
#include <stdbool.h>
#include <stdio.h>

/* Lowers the function `orig` was lowered from once more, under `name`, and
 * returns the new function (the same instructions as `orig` before any
 * pass changed it), or NULL. */
typedef IronLIR_Func *(*IronLIR_LowerAgain)(void *ctx, const IronLIR_Func *orig, const char *name);

typedef struct {
    int params;     /* parameters some copy of which can hand the argument over */
    int variants;   /* owning forms made */
    int calls;      /* calls that hand their argument over */
} IronLIR_KeepMoveStats;

/* Runs on the module right after lowering, before SSA construction and
 * before any other pass. `report`, when not NULL, receives one line per
 * call changed and per owning form made; with `explain` also one line per
 * copy of a parameter and per call that stay as they are, with the reason. */
void iron_lir_move_kept_copies(IronLIR_Module *module, Iron_Program *program,
                               IronLIR_LowerAgain lower_again, void *lower_ctx,
                               FILE *report, bool explain, IronLIR_KeepMoveStats *stats);

#endif
