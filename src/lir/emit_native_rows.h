/* emit_native_rows.h -- lists kept in columns that are given to C (#3601).
 *
 * The C of a native function (a function of the standard library without a
 * body, an `extern func`) is written by hand and knows one layout of a
 * list: whole elements behind `items`. A list with `layout: soa` keeps
 * columns there, and nothing in the type `[T]` says so. */

#ifndef IRON_EMIT_NATIVE_ROWS_H
#define IRON_EMIT_NATIVE_ROWS_H

#include "lir/emit_helpers.h"

/* Finds the element types whose lists C may reach in a way that is not
 * converted at the call, behind an address or as what a function value given
 * to C takes or returns, and notes them in ctx->rows_only: no list of them
 * is kept in columns (#3650). So are those of an element whose address the
 * program takes with `Ptr.of`. Call before the types are written. */
void emit_find_rows_only(EmitCtx *ctx);

/* Whether lists cross between this build and another one, a library or the
 * program that links it. The other build may be the one that gives them to
 * C, so each build tells the runtime what it found, before any list is made
 * (emit_tell_rows_only), and a list asks it for its layout. */
bool emit_shares_lists(const EmitCtx *ctx);
void emit_tell_rows_only(EmitCtx *ctx);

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
