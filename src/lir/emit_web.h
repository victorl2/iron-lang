/* emit_web.h: the C file of a --target=web build, from a module that went
 * through iron_lir_web_main_loop_split (web_main_loop_split.h). Takes and
 * gives what iron_lir_emit_c does.
 */
#ifndef IRON_LIR_EMIT_WEB_H
#define IRON_LIR_EMIT_WEB_H

#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "analyzer/iface_collect.h"

const char *emit_web_module(IronLIR_Module *module, Iron_Arena *arena,
                            Iron_DiagList *diags,
                            IronLIR_OptimizeInfo *opt_info,
                            Iron_IfaceRegistry *iface_reg,
                            bool warn_fusion_break,
                            bool report_compression);

#endif /* IRON_LIR_EMIT_WEB_H */
