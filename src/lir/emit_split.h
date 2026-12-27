/* emit_split.h -- Split collection struct generation, push/free functions, and prescan.
 *
 * This module handles all split collection emission:
 *   - Module-level prescan to identify interface-typed ARRAY_LITs
 *   - Arena-tracked allocation helpers (_iron_sl_track, etc.)
 *   - Per-interface split collection struct generation (Iron_SplitList_<Iface>)
 *   - Per-type push functions (Iron_SplitList_<Iface>_push_<Type>)
 *   - Free functions (Iron_SplitList_<Iface>_free)
 *
 * Extracted from emit_c.c and emit_structs.c (Phase 52, Plan 03).
 */

#ifndef IRON_EMIT_SPLIT_H
#define IRON_EMIT_SPLIT_H

#include "lir/emit_helpers.h"

/* Pre-scan all functions for interface-typed ARRAY_LITs to identify
 * split collections. Populates ctx->split_collection_ids, runs
 * layout analysis and value range analysis. */
void emit_prescan_split_collections(EmitCtx *ctx);

/* Emit arena-tracked allocation helpers (_iron_sl_track,
 * _iron_sl_realloc_tracked, _iron_sl_free_all) as static inline
 * functions into ctx->struct_bodies. Called once before the
 * per-interface loop in emit_type_decls. */
void emit_split_arena_helpers(EmitCtx *ctx);

/* Emit split collection structs, push functions, and free functions
 * for a single interface entry. Called from emit_type_decls for each
 * interface with alive implementors.
 *
 * Writes to ctx->struct_bodies (struct + push + free). With struct_only,
 * only the reduced storage typedefs and the list's struct, which an
 * implementor holding the list needs before the union (#1281).
 * iface_mangled: mangled interface name (e.g., "Iron_Shape")
 * entry: interface registry entry with implementor info
 */
void emit_split_collection_for_iface(EmitCtx *ctx, const char *iface_mangled,
                                      Iron_IfaceEntry *entry, bool struct_only);

/* The order index of a split list (`_order`: the implementor and slot of
 * each element, by position) is what indexing, the position methods, an
 * ordered `for` and map / filter / reduce / forEach read. It is left out
 * of the struct only when nothing emitted for the program uses it, which
 * is not known until every function body is written, so for an interface
 * that may go without it the struct and its helpers are emitted under
 * `#if IRON_SPLIT_ORDER_<iface>` and the macro is defined last (#1673).
 *
 * emit_split_order_optional: every list literal of the interface is
 * `[I, unordered]`: the index can be dropped if nothing uses it. Any
 * other interface always has it.
 * emit_split_note_order_use: called wherever code that needs the index
 * is emitted.
 * emit_split_order_defines: the `#define` of each optional interface,
 * written ahead of the struct definitions once all code is emitted. */
bool emit_split_order_optional(EmitCtx *ctx, const char *iface_mangled);
void emit_split_note_order_use(EmitCtx *ctx, const char *iface_mangled);
void emit_split_order_defines(EmitCtx *ctx, Iron_StrBuf *out);

/* The function that gives the positions of a list of interface values
 * grouped by implementor, each group in the order of the list (#2286), as an
 * `Iron_List_int64_t`; its name, or NULL for a type that is no such list.
 * Written the first time it is asked for. */
const char *emit_split_ensure_group_order(EmitCtx *ctx, const Iron_Type *list_type);

#endif /* IRON_EMIT_SPLIT_H */
