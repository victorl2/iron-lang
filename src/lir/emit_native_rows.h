/* emit_native_rows.h -- lists kept in columns that are given to C (#3601).
 *
 * The C of a native function (a function of the standard library without a
 * body, an `extern func`) is written by hand and knows one layout of a
 * list: whole elements behind `items`. A list with `layout: soa` keeps
 * columns there, and nothing in the type `[T]` says so. */

#ifndef IRON_EMIT_NATIVE_ROWS_H
#define IRON_EMIT_NATIVE_ROWS_H

#include "lir/emit_helpers.h"

/* Writes, for every native function of the module that is given or gives
 * back a list that may be kept in columns, a function of the same signature
 * that hands it rows, and notes it in ctx->native_rows. Call once, after
 * the prototypes of the natives and before any function body. */
void emit_native_rows(EmitCtx *ctx);

/* The function to call for the native `c_name`: the one written above when
 * there is one; otherwise NULL, or `c_name` itself. */
const char *emit_native_in_rows(EmitCtx *ctx, const char *c_name);
const char *emit_native_c_name(EmitCtx *ctx, const char *c_name);

#endif /* IRON_EMIT_NATIVE_ROWS_H */
