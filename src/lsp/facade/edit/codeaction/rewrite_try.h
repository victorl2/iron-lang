#ifndef ILSP_REWRITE_TRY_H
#define ILSP_REWRITE_TRY_H

/* "Rewrite with 'try'" (#2037): the hand-written propagation of an error
 *
 *     match load(path) {
 *         Result.Ok(v) -> { cfg = v }
 *         Result.Err(e) -> { return Result.Err(e) }
 *     }
 *
 * becomes `cfg = try load(path)`, and the same match with an empty Ok arm
 * on a Result[Void, E] becomes the statement `try step()`.
 *
 * The action has no diagnostic behind it. It is offered for a match the
 * request's lines touch, and only when the rewritten program is the same
 * program:
 *   - the match is a statement of a block, with exactly the Ok and the Err
 *     arm of the prelude's Result, in either order, and no else;
 *   - the Err arm is `return Result.Err(<its binding>)` and nothing else;
 *   - the Ok arm assigns exactly its binding with `=` to a binding or to a
 *     field of a binding (a place that runs no code, so the order of
 *     evaluation stays the written one), or is empty when the value is Void;
 *   - the innermost function, method or lambda around the match returns a
 *     Result with the same error type, and is not main;
 *   - no defer, spawn or parallel for body is between the match and the
 *     top of its declaration;
 *   - the match has no comment in it (the rewrite would delete it);
 *   - the edited document, analyzed again, has no error the document did
 *     not have, and has a `try` on the same kind of expression in place.
 * Anything else gets no action.
 *
 * Sentinel code value: ILSP_REWRITE_TRY_SENTINEL sits outside the
 * diagnostic code namespace, next to the organize-imports sentinel, so
 * codeAction/resolve routes the action here. The data of the action names
 * the match by where it starts: diagnostic_idx is its 1-based line and
 * variant_idx its 1-based byte column. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "diagnostics/diagnostics.h"
#include "lsp/facade/types.h"
#include "parser/ast.h"
#include "util/arena.h"

#define ILSP_REWRITE_TRY_SENTINEL (-2)
#define ILSP_REWRITE_TRY_TITLE    "Rewrite with 'try'"
#define ILSP_REWRITE_TRY_KIND     "refactor.rewrite"

struct IronLsp_Document;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct IronLsp_TryRewrite {
    Iron_Span   span;      /* the match statement, replaced as a whole */
    const char *new_text;  /* arena-owned: `x = try e` or `try e` */
} IronLsp_TryRewrite;

/* The rewrites of `program` (the analysis of `doc`, with its diagnostics
 * `diags`) whose match touches the 1-based lines [first_line, last_line],
 * in source order, at most `cap` of them. Returns how many were written
 * to `out`. */
size_t ilsp_try_rewrites(const Iron_Program      *program,
                         struct IronLsp_Document *doc,
                         const Iron_DiagList     *diags,
                         uint32_t                 first_line,
                         uint32_t                 last_line,
                         Iron_Arena              *arena,
                         IronLsp_TryRewrite      *out,
                         size_t                   cap);

/* Which kind the action is offered as under a context.only filter, or
 * NULL when the filter excludes it. No filter, `refactor` and
 * `refactor.rewrite` give "refactor.rewrite"; a filter that asks for
 * quick fixes and not for refactorings gives "quickfix", so that a client
 * which only lists quick fixes on a match still offers the rewrite. */
const char *ilsp_try_rewrite_kind(const char *const *only_kinds, size_t only_n);

#ifdef __cplusplus
}
#endif

#endif /* ILSP_REWRITE_TRY_H */
