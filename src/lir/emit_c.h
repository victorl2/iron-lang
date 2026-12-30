#ifndef IRON_LIR_EMIT_C_H
#define IRON_LIR_EMIT_C_H

#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "analyzer/iface_collect.h"

/* Emit C source from IR module. Returns arena-allocated C string. NULL on error.
 * opt_info must be pre-populated by iron_lir_optimize().
 * iface_reg: interface implementor registry for tagged union generation. May be NULL. */
/* #524: a C symbol of the runtime or standard library headers; a free
 * function of the program with that C name gets the Iron_u_ prefix. */
void iron_lir_emit_add_reserved_c_name(const char *name);

/* Public for the emitter's focused name-mangling unit test. */
const char *iron_lir_emit_c_user_identifier(const char *name,
                                             Iron_Arena *arena);

const char *iron_lir_emit_c(IronLIR_Module *module, Iron_Arena *arena,
                            Iron_DiagList *diags, IronLIR_OptimizeInfo *opt_info,
                            Iron_IfaceRegistry *iface_reg,
                            bool warn_fusion_break,
                            bool report_compression);

/* Emit `#line N "file.iron"` with each Iron source line change, so the
 * C compiler's debug info (-g) points at the Iron source. Off by default. */
void iron_lir_emit_set_line_directives(bool on);
/* Tasks are virtual threads (IRON_TASKS=virtual): a call of a C function says
 * so to the scheduler. Off by default. */
void iron_lir_emit_set_virtual_tasks(bool on);
/* `iron test --allocations` (runtime/iron_alloc_count.h): every instruction
 * of the program stores its Iron line, for the allocations it makes. */
void iron_lir_emit_set_count_allocations(bool on);
/* The package whose library archive the next modules are emitted for
 * (NULL for a program): the archive then defines the initialization its
 * stub declares, `iron_library_init_<package>` (#1612). */
void iron_lir_emit_set_library_package(const char *package);
/* True while emitting a --debug build (the setting above). */
bool iron_lir_emit_debug_build(void);

#endif /* IRON_LIR_EMIT_C_H */
