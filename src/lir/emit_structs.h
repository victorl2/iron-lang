/* emit_structs.h -- Struct body, tagged union, and type declaration emission.
 *
 * This module handles all type declaration emission: forward declarations,
 * topologically sorted struct bodies, interface tagged union types, wrapping
 * constructors, split collection structs, push/free functions, enum
 * definitions, and ADT enum layouts.
 *
 * The main entry point, emit_type_decls(), is called from iron_lir_emit_c()
 * as a single orchestrator that writes into ctx->forward_decls,
 * ctx->struct_bodies, ctx->enum_defs, and ctx->prototypes.
 */

#ifndef IRON_EMIT_STRUCTS_H
#define IRON_EMIT_STRUCTS_H

#include "lir/emit_helpers.h"

/* Emit all type declarations: forward decls, struct bodies (topo-sorted),
 * tagged union types, wrapping constructors, split collection structs,
 * push/free functions, and interface dispatch functions.
 * Writes to ctx->forward_decls, ctx->struct_bodies, ctx->prototypes,
 * and ctx->lifted_funcs. */
void emit_type_decls(EmitCtx *ctx);
/* Settles which holds of a lent interface value yield the value the
 * operation is given (#2088): call once, right after emit_type_decls. */
void emit_settle_lent_holds(EmitCtx *ctx);

/* Emit C forward declarations for `extern func` bindings (raylib and other
 * C library FFI) into ctx->prototypes. Skips lowercase-initial names that
 * are assumed to come from system headers (strlen, etc.). Called by both
 * the native (iron_lir_emit_c) and web (emit_web_module) emitters so the
 * generated C declares InitWindow, ClearBackground, and friends. */
bool emit_optional_void_ptr(const Iron_Type *type);
bool emit_extern_string_result(const Iron_Type *type);
void emit_extern_prototypes(EmitCtx *ctx);
/* The C type of the result and of a parameter in such a prototype. */
const char *emit_extern_result_c(EmitCtx *ctx, Iron_Type *t);
const char *emit_extern_param_c(EmitCtx *ctx, Iron_Type *t);

/* Auto-generate prototypes for foreign-method stubs in stdlib .iron files
 * whose C symbols are not already declared by an included header. This
 * replaces per-function strcmp tables for the raylib bindings. Skips
 * runtime/stdlib header-declared prefixes (Iron_string_, Iron_list_,
 * Iron_math_, Iron_io_, Iron_time_, Iron_timer_, Iron_log_, Iron_hint_).
 * Called from both emit_c.c and emit_web.c so the native and web emitters
 * share the same surface for Iron_window_*, Iron_draw_*, Iron_audio_*, etc. */
void emit_foreign_method_prototypes(EmitCtx *ctx);
bool emit_foreign_method_has_prototype(const char *mangled);

/* The columns of a list of `od` kept in columns, in the order the C names
 * them (Iron_List_<T>_col0, ...): the C name of each member and its type,
 * NULL for a member that is no field. Both are stb_ds arrays the caller
 * frees. */
int emit_list_columns(EmitCtx *ctx, const Iron_ObjectDecl *od, const char ***names, const Iron_Type ***types);

/* Estimate size of a concrete type in bytes (for variant split decisions). */
int emit_estimate_type_size(Iron_ObjectDecl *od);

/* Whether an object of the program extends `name`: its struct then starts
 * with a type tag. */
bool ir_has_subtype(IronLIR_Module *module, const char *name);

#endif /* IRON_EMIT_STRUCTS_H */
