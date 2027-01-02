#ifndef IRON_LIST_OWNERSHIP_H
#define IRON_LIST_OWNERSHIP_H

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

/* Shared wording for ownership diagnostics from typing, storage and capture. */
const char *iron_ownership_expr(Iron_Node *expr, Iron_Arena *arena);
const char *iron_nocopy_message(Iron_Arena *arena, const char *source, bool direct,
                                const struct Iron_Type *nocopy, const char *operation, const char *effect);
void iron_report_nocopy(Iron_DiagList *diags, Iron_Arena *arena, Iron_Node *source,
                        Iron_Span at, bool direct, const struct Iron_Type *nocopy,
                        const char *operation, const char *help);

/* `xs.get(i)` / `xs.get_unchecked(i)`, and `m.get(k)` on a map whose value
 * holds an interface or nocopy part: the element stays the container's and is
 * lent to the expression, like a subscript. */
/* Does a value of type `t` own a list, a map or a set, itself or in an
 * object, tuple or optional it holds by value? Such a value has one owner
 * and is never duplicated implicitly (E0328). */
bool iron_type_owns_list(const struct Iron_Type *t);
/* Is a value of type `t` lent to a call with its lists, and not copied? It
 * owns a list, a map or a set as iron_type_owns_list says, or in an array of
 * fixed size, a bounded vector or an optional field (#2430). Naming such an
 * array copies it with its lists (no E0328), but a call is no copy. An enum
 * is not walked: a list in a payload changes only with the whole enum
 * (E0235), so a copy of it cannot be told from the list itself. */
bool iron_type_lends_lists(const struct Iron_Type *t);
bool iron_is_lending_getter(Iron_Node *n);
/* An element read that always produces an owned result. */
bool iron_is_owned_element_getter(Iron_Node *n);
/* `.copy()` written on such an accessor: the request for its result. */
bool iron_is_getter_copy_request(Iron_Node *n);

/* Suffix for a field initialized from a borrowed parameter, or NULL when
 * copying it is unavailable. */
const char *iron_init_copy_suffix(const Iron_Field *field);

/* Report an operation that would duplicate or consume caller-owned storage. */
Iron_Param *iron_lent_parameter(Iron_Node *value);
/* Whether parameter `i` of a declared signature is given the address of
 * the caller's place beside its value (#2781): it keeps its bytes inline
 * (iron_type_keeps_bytes_inline), it is not `var`, and the function hands
 * out a view, as its result or through a `var` view parameter. The same
 * answer as iron_func_type_lends_source gives for the type of a function
 * value, which has no `var` parameter. */
bool iron_params_lend_source(Iron_Node **params, int count, const struct Iron_Type *result, int i);
bool iron_report_lent_use(Iron_Arena *arena, Iron_DiagList *diags, Iron_Node *value,
                          const char *operation, const char *effect);

/* The decided way to keep a nocopy value handed to a function (#2299): the
 * parameter is a `shared` handle. `name` is the parameter, `param_type` its
 * declared type and `part` the nocopy part of that type. Arena text. */
const char *iron_keep_through_shared_help(Iron_Arena *arena, const char *name,
                                          const struct Iron_Type *param_type,
                                          const struct Iron_Type *part);

/* A dynamic list is never duplicated implicitly (#174). Where a list gets a
 * new owner (a binding initializer, an assignment, a constructor argument
 * that becomes a field, a list element, a push / insert / set argument, or
 * a return of anything but an owned local) the value must be a fresh list:
 * a literal, a call result, `a.copy()` or `a.take()`. A list that already
 * lives in a variable, parameter, field or element is rejected there with
 * E0328. Passing a list to a function or method borrows it and is not
 * affected.
 *
 * An interface value, and an object, tuple, optional, enum, fixed array
 * or bounded vector holding one by value (#1566 for the last three),
 * follows the same rule at the same places (#1376): what it holds, and so
 * what a copy costs, is not visible where it is used. `x.copy()` is its
 * fresh value, and `x.take()` moves a local binding of one (#1473).
 *
 * Runs after type checking; reads resolved types only. */
void iron_list_ownership_check(Iron_Program *program, Iron_Arena *arena,
                               Iron_DiagList *diags,
                               const _Atomic bool *cancel_flag);

/* Is `node` a `get` or a `get_unchecked` of a list, or a `get` of a map,
 * that lends its result where the collection keeps it (a value with an
 * interface value or a `nocopy` part in it)? A method that changes its
 * receiver, called on it, changes the collection (#1832). */
bool iron_ast_get_lends(const Iron_Node *node);

/* The index `k` of `xs.get(k)` or `xs.get_unchecked(k)` on a list that
 * lends the element (it is `xs[k]` in place), NULL for any other node. */
Iron_Node *iron_ast_lent_item_index(const Iron_Node *node);

#endif /* IRON_LIST_OWNERSHIP_H */
