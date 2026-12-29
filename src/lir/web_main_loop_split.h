/* web_main_loop_split.h: the frame loop of a raylib program on --target=web.
 *
 * A page never gets the thread back from `while not Window.should_close()`,
 * so a web build has no such loop: the browser calls a function once per
 * frame. Before the optimizer runs, this pass splits `main` at the header of
 * its frame loop:
 *
 *   - `main` keeps what runs before the loop,
 *   - IRON_WEB_FRAME_FUNC (IronLIR_Module.web_frame) gets the loop and what
 *     runs after it, and one call of it is one round of the loop.
 *
 * Both return whether there is another round. A local that both use is a
 * static of the C file (an ALLOCA with global_name and frame_static), which
 * every pass of the optimizer takes for a global, so a value is not kept in a
 * register or in the C stack of a function that has returned. emit_web.c
 * writes the C `main` that calls the first and gives the second to
 * emscripten_set_main_loop.
 *
 * A loop that asks whether the window should close and cannot be split is an
 * error, since the page would hang in it:
 *   IRON_ERR_WEB_MULTIPLE_MAIN_LOOPS       (700) a second frame loop
 *   IRON_ERR_WEB_NON_CANONICAL_MAIN_LOOP   (701) another condition
 *   IRON_ERR_WEB_NESTED_MAIN_LOOP          (702) inside another loop or an open block
 *   IRON_ERR_WEB_MAIN_LOOP_WRONG_FUNCTION  (703) in another function than main
 *
 * Nothing happens on IRON_TARGET_NATIVE.
 */
#ifndef IRON_LIR_WEB_MAIN_LOOP_SPLIT_H
#define IRON_LIR_WEB_MAIN_LOOP_SPLIT_H

#include "lir/lir.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "cli/build.h"

/* (A name with two underscores is one the compiler makes: no program can
 * declare it, and its C name is the same.) */
#define IRON_WEB_FRAME_FUNC "__iron_web_frame"

void iron_lir_web_main_loop_split(IronLIR_Module *module,
                                  Iron_Arena      *arena,
                                  Iron_DiagList   *diags,
                                  IronBuildTarget  target);

#endif /* IRON_LIR_WEB_MAIN_LOOP_SPLIT_H */
