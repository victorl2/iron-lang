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

/* An end that no expression and no assignment stands for: a local ends with
 * its block, the binding of a match arm with the arm, the variable of a loop
 * over a map with the round, a temporary with its full expression, and what
 * a `for` loop runs over or a `match` is on when it is left (#3130). */
typedef enum {
    IRON_VIEW_END_LOCAL,
    IRON_VIEW_END_PAYLOAD,
    IRON_VIEW_END_ROUND,
    IRON_VIEW_END_TEMPORARY,
    IRON_VIEW_END_ARGUMENT,
    IRON_VIEW_END_LEFT
} Iron_ViewEndKind;

typedef struct Iron_ViewEnd {
    Iron_ViewEndKind   kind;
    const Iron_Node   *at;       /* the declaration, the pattern, the loop, the expression */
    const char        *name;     /* of the binding; NULL for a temporary, `_` for the parts
                                  * of a tuple that are given no name */
    /* The `drop` blocks that run there, at least one. */
    const Iron_Node  **blocks;
    int                block_count;
} Iron_ViewEnd;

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
 * `element` (may be NULL) is told what a view is where one of its elements
 * is named: `at` is `m[i]` with `m` a view, or a `for` loop over a view
 * (its variable is an element), and `origin` is where a value `m`, or the
 * iterable, may hold there was made. Once or more for a pair, on any pass
 * of the flow; the pairs of `at` are complete when the flow has settled,
 * which is before `live` and `given` are told anything (#2721).
 * `element` and `named` are told `part` with each value too (#2547).
 * `part`: the value is the result of a call that was given the view taken
 * at `origin` (or the list or the String `origin` names): the function
 * may have returned a view of that source or of a list or a String stored
 * anywhere under it (#2695).
 * Nothing is reported.
 *
 * `holds` (may be NULL) says whether the call `event` borrows its operand
 * `operand`, a place, until it returns (a pointer or `var` parameter, a
 * receiver, a value that is lent and not copied): 0 no, 2 when the callee
 * is given the address of the place for certain (a `var` parameter, the
 * receiver of a method that may change it; a pointer parameter is not
 * asked about), 1 otherwise (a value that may be read out of a copy). When the place is
 * reached through a view (`v[i].f`), every value that view may be is read
 * when the call returns: the call is asked about it as about any view made
 * before, and `live` is told for the call itself, with `held` 1 (#2747), or
 * 2 when the call is given the address of bytes that lie in the element
 * itself (also told for an argument written after that operand): a change that puts another element there (a reverse, a sort) is
 * then one the call minds and the view does not (#3081). `may_change` is
 * asked before that is known, and answers for both.
 * `under` is set for every event that ran between the place where the
 * address of such an operand was made for certain (`holds` says 2) and
 * the return of the call: the call itself, a later operand of it, a
 * callee that is an expression (#2821).
 * `past` (`live`, `given`): the view was taken through the binding of a
 * `match` arm, and that arm had ended when the value was read. The arm holds
 * its subject for as long as it runs and no longer, so only such a read is
 * one of what a change of the subject gave back (#3089). For an arm inside
 * another one whose payload it matches, the outer one is meant.
 * `copied`: what reads the view is the return of such a call, for an operand
 * `holds` says 1 of: it may have been read out of a copy where it was
 * written, before the event (#3001). */
typedef struct Iron_ViewLive {
    void *ctx;
    bool (*may_change)(void *ctx, Iron_Node *event, Iron_Node *origin, bool part);
    void (*live)(void *ctx, Iron_Node *event, Iron_Node *origin, bool part, int held,
                 bool under, bool past, bool copied);
    void (*given)(void *ctx, Iron_Node *event, Iron_Node *operand, Iron_Node *origin, bool part,
                  bool past);
    void (*element)(void *ctx, Iron_Node *at, Iron_Node *origin, bool part);
    int (*holds)(void *ctx, Iron_Node *event, Iron_Node *operand);
    /* May the result of the call `call` hold a pointer to what its operand
     * `operand` lends it (it returns the pointer it was given, or
     * something that keeps it)? Asked for an operand that is itself a call
     * (`use(first(v[0]))`): the result then stands for what that call
     * borrowed. NULL: taken to be so whenever the type of the result can
     * hold a pointer. */
    bool (*carries)(void *ctx, Iron_Node *call, Iron_Node *operand);
    /* What this check keeps from one function of a program to the next
     * (what each callee leaves in its `var` view parameters). The caller
     * owns the slot, starts it NULL and ends it with
     * iron_view_live_forget(); NULL: nothing is kept. */
    void **memo;
    /* (may be NULL) What a view binding is where it is named: `at` is a
     * view-typed name as it is read (`m` in `m[i] = e`, in `for s in m`, as
     * an argument, under `.slice()`), `origin` where a value the binding
     * may hold there was made. Once or more for a pair, on any pass of the
     * flow. For the rules that name a view by one list and must be asked
     * once for each list a `var` view that is assigned may be a view of
     * (#2427). */
    void (*named)(void *ctx, Iron_Node *at, Iron_Node *origin, bool part);
    /* (may be NULL) Is the argument `operand` of the call `call` lent for a
     * view the call hands out (a String, an array of fixed size or a
     * bounded vector given to a function that returns a view)? The callee
     * then takes its view of the caller's place, so the place is a view
     * itself from where it is evaluated until the call returns: every later
     * argument and the call are asked about it with `origin` the operand
     * (#3081). `through`: the operand is an element reached through a view,
     * and the values it may be are those of that view. */
    bool (*lends)(void *ctx, Iron_Node *call, Iron_Node *operand, bool through);
    /* (may be NULL) A call leaves a view of `origin` in a variable it was
     * given for a `var` parameter. The argument may be one `lends` was asked
     * about, and the view is read after the call. */
    void (*left)(void *ctx, const Iron_Node *origin);
    /* (may be NULL) Set before the flow starts when some call of the
     * function is given the address of bytes in an element of a view
     * (`held` 2). */
    bool *in_element;
    /* (may be NULL, both or none) As `may_change` and `live`, for the end
     * `end`, which `may_end` is asked about once, for every view: the same
     * one for every way the scope is left, allocated in the arena given to
     * iron_view_live(). A binding that holds nothing there (a
     * local that was moved out by `take()`, a `var` that is null) has no
     * end. */
    bool (*may_end)(void *ctx, const Iron_ViewEnd *end);
    void (*live_end)(void *ctx, const Iron_ViewEnd *end, Iron_Node *origin, bool part, bool held,
                     bool under, bool past, bool copied);
    /* (with them) The blocks of what is kept for `n`, a call, an operation
     * or a `for` loop, when the place it was read from was changed
     * meanwhile: the kept value may be the last one. Appended to `blocks`
     * (stb_ds). */
    void (*kept)(void *ctx, const Iron_Node *n, const Iron_Node ***blocks);
} Iron_ViewLive;

void iron_view_live_forget(void **memo);

/* Does `callee`, a function or a method whose body is read, leave in its
 * `var` view parameter `param` only what it was given there or a slice of
 * it (`cur = cur.slice(1, cur.len())`)? The variable given for it is then
 * a view of the same source after the call. False when the body is not
 * read (an interface signature, a generic function). `memo` as in
 * Iron_ViewLive. */
bool iron_view_var_param_keeps(Iron_Program *program, void **memo, const struct Iron_Node *callee,
                               const struct Iron_Node *param);

/* May `callee` leave in its `var` view parameter `dst` a view of its
 * parameter `src`? True too when the body of `callee` is not read. */
bool iron_view_var_param_from(Iron_Program *program, const struct Iron_Node *callee,
                              const struct Iron_Node *dst, const struct Iron_Node *src);

void iron_view_live(Iron_Program *program, Iron_Node *root, Iron_Arena *arena,
                    const Iron_ViewLive *client);

/* The slice a `for` loop makes in its header of a view of a list made
 * there too (`for x in xs.view().slice(a, b)`) when its bounds do nothing
 * but read: a number, a name or a field of type Int (not a `pub` field,
 * which is read through a getter), `p.len()` of a list or a view that is
 * a name or a field, and sums, differences, products, quotients and
 * remainders of those. Evaluating such a bound
 * may stop the program and changes nothing, so the list is as the view
 * found it when the loop starts, and the loop is compiled as the loop
 * over the list from `a` to `b` (#2357, for_view_list in hir_to_lir.c).
 * `e` is the iterable with any `.as_view()` taken off; NULL when it is
 * not such a slice. Does not look at what is sliced. */
const Iron_MethodCallExpr *iron_for_header_slice(const Iron_Node *e);

unsigned iron_natural_alignment(const struct Iron_Type *t);

/* W0631: `//iron:inline` on a function that calls itself. */
void iron_hint_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

/* E0368: `//iron:align` below the natural alignment, or an over-aligned
 * value in storage that cannot honor it yet. */
void iron_align_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

#endif /* IRON_VIEW_CHECK_H */
