#ifndef IRON_VIEW_CHECK_H
#define IRON_VIEW_CHECK_H

#include "parser/ast.h"
#include "analyzer/scope.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

/* The borrow rules of views (manual 2.15): a view never escapes its block
 * (E0369) and its source is not resized, reassigned or taken while the
 * view is in use (E0370). Runs after type checking and capture analysis;
 * reads resolved types, and the annotations of the payloads of a generic
 * enum, whose names `global_scope` (may be NULL) settles. */
void iron_view_check(Iron_Program *program, Iron_Scope *global_scope, Iron_Arena *arena,
                     Iron_DiagList *diags, const _Atomic bool *cancel_flag);

/* The same flow for another reader (borrow_structural.c, #2228): which views
 * are read after which events. `may_change` is asked, at each expression and
 * each assignment of `root` in the order they take effect, about each view
 * value that has been made by then: `origin` is where it was made (the
 * expression that takes the view from something that is not a view, or a
 * view parameter). When it answers true and that value is read later on
 * some path (indexed, looped over, given to a call, returned), `live` is
 * told, once or more for a pair. An event is never asked about the views it
 * is itself given: the call that is given a view reads it before it runs.
 * `given` is told what those are instead: each view value the operand
 * `operand` of `event` may be, once or more for a triple.
 * Nothing is reported. */
typedef struct Iron_ViewLive {
    void *ctx;
    bool (*may_change)(void *ctx, Iron_Node *event, Iron_Node *origin);
    void (*live)(void *ctx, Iron_Node *event, Iron_Node *origin);
    void (*given)(void *ctx, Iron_Node *event, Iron_Node *operand, Iron_Node *origin);
} Iron_ViewLive;

void iron_view_live(Iron_Program *program, Iron_Node *root, Iron_Arena *arena,
                    const Iron_ViewLive *client);

unsigned iron_natural_alignment(const struct Iron_Type *t);

/* W0631: `//iron:inline` on a function that calls itself. */
void iron_hint_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

/* E0368: `//iron:align` below the natural alignment, or an over-aligned
 * value in storage that cannot honor it yet. */
void iron_align_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

#endif /* IRON_VIEW_CHECK_H */
