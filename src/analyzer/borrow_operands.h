/* borrow_operands.h — B3: an operand read in place is not changed by a later
 * operand of the same operation (#1522). See borrow_operands.c. */
#ifndef IRON_BORROW_OPERANDS_H
#define IRON_BORROW_OPERANDS_H

#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
#include "parser/ast.h"
#include "util/strbuf.h"

#include <stdbool.h>
#include <stdint.h>

/* The steps that are kept of a place, and of one that grew through calls
 * from a value of a type that can hold another of its own (#1738). */
#define IRON_OPERAND_STEPS 16
#define IRON_OPERAND_GROWN 8

/* What a function may change that its caller can name. */
typedef enum {
    IRON_OPW_PARAM,     /* under the argument given for params[index] (a `var` parameter) */
    IRON_OPW_SELF,      /* under the receiver */
    IRON_OPW_GLOBAL,    /* under a global */
    IRON_OPW_HANDLE,    /* under some value of type `pointee` reached through a pointer or a handle */
    IRON_OPW_GLOBALS,   /* some global the summary cannot name */
    IRON_OPW_UNKNOWN,   /* it runs a function value: what that changes is not known here */
    /* Two facts that depend on the rest of the program, kept beside the
     * changes they stand for so that a library stub can state them and a
     * consumer read them against its own program (#1635). Neither is a
     * change by itself. */
    IRON_OPW_CALLS,     /* it calls the interface method `global` (its signature) */
    IRON_OPW_BLOCKS,    /* it copies or ends a value whose type does not say which blocks run */
    /* No change either: while a function it was given runs (params[index];
     * -1: any function it is given), a call it makes holds the place that
     * `base` and the steps name, by value or, with `by_address`, by an
     * address that a change of the container ends, and uses it afterwards
     * (#1534). `base` is IRON_OPW_SELF, IRON_OPW_PARAM (`base_index`),
     * IRON_OPW_GLOBAL (`global`), IRON_OPW_HANDLE (`pointee`), or
     * IRON_OPW_ALL for a place the list cannot name. A caller that knows
     * the function it gives compares what that function changes with the
     * place. */
    IRON_OPW_LENDS,
    /* No change either: while the function makes the change `during` (an
     * entry as this list would hold it; NULL: any change it makes), a call
     * or an operation of its own holds the place that `base` and the steps
     * name, as IRON_OPW_LENDS names one, and uses it afterwards (#2734).
     * Recorded where the function itself cannot tell whether the two are
     * one place: the place lies under a view parameter (`base`
     * IRON_OPW_PARAM, `base_index`), whose list is the caller's, or the
     * change is written through one. The call that gives the view places
     * both and compares them. `base` IRON_OPW_ALL: any place under a view
     * the function is given, or one a reference reaches. */
    IRON_OPW_HELD,
    /* No change either: the function calls the function it was given for
     * params[index] (-1: any it is given) with, as that function's
     * argument `slot`, a view of the place that `base` and the steps name
     * (`opaque`: of something stored under it). What the function behind
     * the parameter holds under its view parameter, and writes through it,
     * the caller that names that function places there (#2734). `base`
     * IRON_OPW_ALL: a view of a place the list cannot name. */
    IRON_OPW_GIVES,
    /* No change either: the function calls the function it was given for
     * params[index] (-1: any it is given) with, as that function's
     * argument `slot`, a function: the one it was given for
     * params[base_index] (`base` IRON_OPW_PARAM), one it names or a lambda
     * it wrote (IRON_OPW_GLOBAL, `global`), or one the list cannot name
     * (IRON_OPW_ALL). The call that names the function given for `index`
     * reads what that one does with its own function parameter: the views
     * it gives it, the places it lends while it runs (#2991). */
    IRON_OPW_PASSES,
    IRON_OPW_ALL        /* more than is recorded */
} Iron_OperandWriteKind;

typedef struct Iron_OperandWrite {
    Iron_OperandWriteKind kind;
    int                   index;
    const Iron_Node      *global;   /* its declaration */
    /* IRON_OPW_GLOBAL read from a library stub, with no declaration: the
     * name of the private global the line states (kept for the program).
     * Read by the rule for a view alone (stated_effects, #1770). */
    const char           *hidden;
    const struct Iron_Type *pointee;
    const char           *steps[IRON_OPERAND_STEPS];   /* a field; NULL: an element */
    /* The type of the value step i is taken from (types[0] with no step:
     * of the place itself); NULL when not known. */
    const struct Iron_Type *types[IRON_OPERAND_STEPS];
    int                   depth;
    Iron_OperandWriteKind base;       /* IRON_OPW_LENDS: the root of the place */
    int                   base_index; /* IRON_OPW_LENDS with base IRON_OPW_PARAM */
    bool                  by_address; /* IRON_OPW_LENDS, IRON_OPW_HELD */
    /* IRON_OPW_HELD: the change the place is held under, kept for the
     * program (iron_borrow_operand_forget). `own`: it is made by the call
     * the place is lent to; otherwise by an operand evaluated after the
     * place was read. */
    const struct Iron_OperandWrite *during;
    bool                  own;
    int                   slot;       /* IRON_OPW_GIVES, IRON_OPW_PASSES */
    int                   group;      /* the same: the call that gives it, numbered in the function */
    /* IRON_OPW_PASSES with a lambda in `global`: the function it is
     * written in. */
    const Iron_Node      *owner;
    bool                  beside;     /* IRON_OPW_GIVES: the call also gives a function that is not one the function was given */
    /* A place given to a function without a body, which may change
     * anything under it (#2135): kept through the callers of that
     * function, so that an element of a list they are given counts as
     * replaced. Written to a stub as `*` after the place. */
    bool                  opaque;
    /* An earlier entry of the list names a place this one lies in (a list
     * that is added to, and here an element of it that is replaced). Every
     * reader but one is answered by that entry and is not shown this one;
     * the variable of a `for` loop is held to its element, which the entry
     * for the list does not reach (#2135). Kept through the callers of the
     * function, and written to a stub after the entry that covers it. */
    bool                  covered;
    /* The value in the place is changed where it lies, by a method called
     * through its interface, and not (or not only) replaced by another
     * value: what the arm of a type match on the place was lent is then
     * changed as well (#2584). Two changes of one place are one entry, and
     * it says this when either does. */
    bool                  inside;
    /* The place is a list that is only added to here (`push`, `insert`,
     * `spare`): no element of it is released. A loop over an array of
     * fixed size or a bounded vector, which no pin protects, is hit by a
     * change of the vector or of a place around it unless the change says
     * this (#2288). Not set: the place may lose or replace what it holds.
     * Written to a stub as `+` after the place. */
    bool                  adds;
    /* What the place holds is given another value, owns no memory, and has a
     * `drop` block (an object of numbers with one, or what holds such an
     * object): nothing is freed, and the block runs. Shown to the variable
     * of a `for` loop, which is a copy of the bytes of its element (#2392),
     * and to what an operation was lent (#2581). Of IRON_OPW_LENDS and
     * IRON_OPW_HELD: the place is held for a part with such a block alone. Written to a stub as `~` after the place. */
    bool                  drops;
    /* IRON_OPW_ALL read from a library stub: what the function changes far
     * from what the call gives it (through a handle it kept, by running a
     * function it kept, in the methods and blocks of the program) is listed
     * in the entries after this one. Not set: anything, anywhere. */
    bool                  listed;
    Iron_Span             cause;    /* where the function does it */
} Iron_OperandWrite;

/* One node of the body of `decl`, seen by the walk that reads what a
 * function changes (borrow_structural.c): adds to `found` (stb_ds). */
void iron_borrow_operand_write_visit(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                     Iron_Node *n, Iron_OperandWrite **found);

/* May the node `n` of a body (itself, not the nodes under it) assign the
 * global `global` as a whole (`g = v`): directly, by giving it to a `var`
 * parameter or to a function value, through what its callee does
 * (iron_borrow_structural_writes_of), through a `drop` or `copy` block that
 * may run there, or by running a function value or code the list of changes
 * cannot name? An answer that errs is true. A lambda written in `n`,
 * or bound to a `val` that `n` names, is not read: the caller walks its
 * body. `but_params`, not NULL: a call of a
 * function that this function was given counts as one that does not. */
bool iron_borrow_operand_may_assign_global(const Iron_BorrowSummaries *table, Iron_Node *n,
                                           const Iron_Node *global, const Iron_Node *but_params);

/* Does the node `n` assign the local `local` as a whole, by its name or by
 * giving it to a `var` parameter? What a lambda or a function value does is
 * not in the answer. */
bool iron_borrow_operand_assigns_local(const Iron_BorrowSummaries *table, Iron_Node *n,
                                       const Iron_Node *local);

/* The same of a list of changes: that of a function its caller runs.
 * `but_params`: leave out what a function it was given does. */
bool iron_borrow_operand_writes_assign_global(const Iron_OperandWrite *writes,
                                              const Iron_Node *global, bool but_params);

/* May the callee of `call` call the function it is given for the argument
 * `index` before it returns (borrow_structural.c)? */
bool iron_borrow_call_runs_argument(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                    int index);

/* Does the node `n` of the body of `decl` (itself, not the nodes under it)
 * run a function value of an origin the code does not show: one read out
 * of a field, an element, a `var` or a global, by the node or by what it
 * calls? (A `drop` or `copy` block that may run there is asked with
 * iron_borrow_operand_function_runs_unknown.) Not a lambda
 * written at the call or bound to a `val`, a function named there, or a
 * function `decl` was given (the call that gives it knows what it
 * changes). What such a function changes is not known where it runs
 * (IRON_OPW_UNKNOWN). */
bool iron_borrow_operand_runs_unknown(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                      Iron_Node *n);

/* The same for a function that is run by code which is not read (a
 * function given by name to a function value): does it run such a function
 * value, by itself, through what it calls, or as one of its own
 * parameters, which that code fills? */
bool iron_borrow_operand_function_runs_unknown(const Iron_BorrowSummaries *table,
                                               const Iron_Node *fn);

/* What a declaration without an Iron body changes, from its summary; for
 * the signature of an interface method, what its implementations change. */
void iron_borrow_operand_write_summary(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                       Iron_OperandWrite **found);

/* The declarations whose changes a call or an argument of `n` brings into
 * the function that contains it, beyond its callee: an `init`, the
 * implementations behind an interface signature, a function given by name
 * (appended to `out`, stb_ds). */
void iron_borrow_operand_write_edges(const Iron_BorrowSummaries *table, Iron_Node *n,
                                     const Iron_Node ***out);
/* The `drop` and `copy` blocks the parameters of `decl` may run: what they
 * change (added to `found`), and the blocks themselves (appended to `out`). */
void iron_borrow_operand_write_params(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                      Iron_OperandWrite **found);
void iron_borrow_operand_param_edges(const Iron_Node *decl, const Iron_Node ***out);
/* Is the argument `arg` of the call `op` lent for the view the call hands
 * out: a String, an array of fixed size or a bounded vector given to a
 * function that returns a view (iron_params_lend_source)? The view is then
 * of the caller's place. */
bool iron_borrow_operand_lends_source(const Iron_BorrowSummaries *summaries, const Iron_Node *op,
                                      const Iron_Node *arg);

/* While `on`, the lists that are computed also carry IRON_OPW_CALLS and
 * IRON_OPW_BLOCKS: set by the writer of a stub around its own table
 * (borrow_stub.c), off during a check. */
void iron_borrow_operand_far_markers(bool on);
/* For a declaration of a library stub: the implementations and blocks of
 * this program its list of changes depends on (appended to `out`). */
void iron_borrow_operand_stub_edges(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Iron_Node ***out);
/* The `drop` and `copy` blocks a value of type `t` may run where it ends,
 * is replaced or is copied: those of the type and of what it holds by
 * value or behind a `shared` handle, and every block of the program for a
 * value whose type does not say what it holds (an interface value, a
 * function, a type parameter). stb_ds, kept until the next program; NULL
 * when there is none. A pointer runs no block of its pointee. */
const Iron_Node **iron_borrow_operand_blocks_of(const struct Iron_Type *t);
/* The same question about one value. A function value ends what a lambda of
 * the program captured (or what a library says its own hold), not any block;
 * and one closure or one object runs its own blocks, so two blocks the type
 * stands for need not both run. `ends`: may the end of a value of type `t`
 * run `block`? `ends_then`: may the end of one value run `a` and then `b`?
 * True when it cannot be told. */
bool iron_borrow_operand_ends(const struct Iron_Type *t, const Iron_Node *block);
bool iron_borrow_operand_ends_then(const struct Iron_Type *t, const Iron_Node *a, const Iron_Node *b);
/* What those two answers rest on, for a unit's key: 0 for a type that runs
 * no block. */
uint64_t iron_borrow_operand_ways_hash(const struct Iron_Type *t);
/* The expressions that only look into a value, which runs no block
 * (stb_ds map, the caller's). iron_borrow_blocks_note() is given every
 * node of a body, parents first, and marks them. */
typedef struct { const Iron_Node *key; char value; } Iron_BlockReads;
void iron_borrow_blocks_note(const Iron_BorrowSummaries *table, const Iron_Node *n,
                             Iron_BlockReads **set);
/* The `drop` and `copy` blocks that may run where `n` is written: those of
 * the type of an expression whose value may be copied, replaced or ended
 * there, and those of what a lambda or a task written there captures.
 * Appended to `out` (stb_ds; a block may be there twice). Nothing for a
 * node `set` has marked, for the name of a function or a type, and for a
 * statement. */
void iron_borrow_blocks_at(const Iron_Node *n, Iron_BlockReads *set, const Iron_Node ***out);
/* Does the type of the expression `n` show that its value is or holds one
 * whose `drop` or `copy` block is `block`? iron_borrow_blocks_at also gives
 * the blocks that a function, an interface value or a type parameter may
 * hide. False for a node that is no expression. */
bool iron_borrow_block_shown(const Iron_Node *n, const Iron_Node *block);
/* The `drop` blocks the assignment `n` may run when it stores: those of the
 * value the target had, by the type of the target (#2614). They are not
 * those of the value that is stored: `s = Quiet()` on a place of interface
 * type, `e = E.None`, `d = null`. Appended to `out` (stb_ds); nothing for
 * any other node, and for an assignment that gives a place its first value.
 * `decl` is the function `n` is written in (NULL: not known). */
void iron_borrow_blocks_replaced(const Iron_Node *decl, const Iron_Node *n, const Iron_Node ***out);
/* iron_borrow_blocks_at without what a function value or a type parameter
 * may hide: the blocks the types show, those of the implementors for an
 * interface value. */
void iron_borrow_shown_blocks_at(const Iron_Node *n, Iron_BlockReads *set, const Iron_Node ***out);
/* Does the `copy` block `block`, one of those of iron_borrow_shown_blocks_at,
 * run where `n` is written, as `n` is evaluated? _HERE: every time.
 * _MAYBE_HERE: there, when the value has the part that runs it. _NOT_SHOWN:
 * a `drop` block, or a value that the text does not show to be copied: a
 * new one is moved, and a list of blocks has those of its type too. `set`
 * is that of iron_borrow_blocks_note(). */
typedef enum { IRON_COPY_NOT_SHOWN, IRON_COPY_MAYBE_HERE, IRON_COPY_HERE } Iron_CopyTime;
Iron_CopyTime iron_borrow_copy_time(const Iron_Node *n, const Iron_BlockReads *set,
                                    const Iron_Node *block);
/* Is a value with a block copied where `n` is written: a name or a part of a
 * value that is kept, a slice, or what `copy()` or `get` read out? `set` as
 * there. */
bool iron_borrow_copied_at(const Iron_Node *n, const Iron_BlockReads *set);
/* The `drop` blocks that run where something ends that no expression and
 * no assignment stands for (#3130), each a stb_ds array of the caller's in
 * which a block may be there twice. `owned`: those of what ends there for
 * certain. `late`: those of what something else holds as well when the
 * binding is made (what a second name of a handle or a function value
 * refers to, a payload that is only lent to the arm, the lock of a guard),
 * and which end with the binding when that other holder ended first. */
typedef struct {
    const Iron_Node **owned;
    const Iron_Node **late;
} Iron_EndBlocks;
/* `decl`, a `val` or a `var` of a function, ends with its block; `binding`
 * is the index of the name for one that takes a tuple apart, 0 otherwise.
 * Nothing for a name of a `heap` value, which only `free` ends. */
void iron_borrow_blocks_of_local(const Iron_Node *decl, int binding, Iron_EndBlocks *out);
/* The binding of a match arm ends with the arm; `type` is the type of the
 * payload and `subject` what is matched on, the root of which a lambda or a
 * task names (`captured`). It owns a copy when naming the type copies it,
 * and is lent the payload otherwise. */
void iron_borrow_blocks_of_payload(const Iron_Node *subject, const struct Iron_Type *type,
                                   bool captured, Iron_EndBlocks *out);
/* The variable of the loop `loop` ends with the round: `second` for `v` in
 * `for (k, v) in m`. The entries of a map or a set are copied out, but for
 * those with a part that cannot be copied; an element of a list or an array
 * is only named. */
void iron_borrow_blocks_of_round(const Iron_Node *loop, bool second, Iron_EndBlocks *out);
/* The temporaries of `n` that end
 *   - with the full expression `n`, of which nothing is made (_STATEMENT)
 *     or which gives its own value away (_KEPT);
 *   - where the `for` or the `match` that was entered with `n` is left: the
 *     value `n` is, or is a part of (_ENTERED);
 *   - as soon as the call `n` returned: what it was given, but for a value
 *     that cannot be copied, which lasts to the end of the full expression
 *     (_CALL). */
typedef enum {
    IRON_TEMPORARIES_STATEMENT,
    IRON_TEMPORARIES_KEPT,
    IRON_TEMPORARIES_ENTERED,
    IRON_TEMPORARIES_CALL
} Iron_Temporaries;
void iron_borrow_blocks_of_temporaries(const Iron_Node *n, Iron_Temporaries which,
                                       const Iron_Node ***out);
/* Those of the value of `n` when it is a temporary, which nothing takes
 * over: none for a place. */
void iron_borrow_blocks_of_temporary(const Iron_Node *n, const Iron_Node ***out);
/* Those of the temporaries a `match` on `subject` keeps to its end beside the
 * value it is on: what a view or a pointer without a name, which the subject
 * is read through, is of (#3142). */
void iron_borrow_blocks_of_match_sources(const Iron_Node *subject, const Iron_Node ***out);
/* The `drop` blocks that run when a kept value of the type of `e` is given
 * back as the last one, appended to `out`. */
void iron_borrow_blocks_of_kept(const Iron_Node *e, const Iron_Node ***out);
/* May making a value of type `t`, or the value of `n`, run a `copy` block? */
bool iron_borrow_copy_block_in(const struct Iron_Type *t);
bool iron_borrow_copies_at(const Iron_Node *n);

/* An operand that a call or an operation of `fn` holds while something
 * changes the place it was read from: a later operand, or the callee. The
 * rule of this file reports those (iron_borrow_rule_operands); the value
 * that was read is kept until the call returns. And the array a `for` loop
 * runs over, which is copied for it, when the body changes it. */
typedef struct { const Iron_Node *op, *operand; } Iron_KeptOperand;
void iron_borrow_kept_operands(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                               Iron_Arena *arena, Iron_DiagList *diags, Iron_KeptOperand **out);

/* Has the program any such block at all? */
bool iron_borrow_operand_any_blocks(void);
/* Is `is_one` true of some `drop` or `copy` block of the program (those a
 * library's stub declares included)? */
bool iron_borrow_operand_is_stub_blocks(const Iron_Node *d);   /* `__iron_changes_blocks_<package>` */
bool iron_borrow_operand_some_block(bool (*is_one)(const Iron_Node *block, void *ctx), void *ctx);
/* Forget what was read of a program (its `drop` and `copy` blocks). */
void iron_borrow_operand_forget(void);
/* `loop` is a `for` loop of `decl` over a view and `call` a call: may the
 * variable of the loop, or a binding that views the element through it,
 * be used after the call before the next round starts, lent to the call,
 * or read by a task? True as well when that is not known: a call that is
 * not written in the body of the loop, or in a lambda or a task there
 * (#2726; "The variable of a loop over a view, for the callers" in
 * borrow_operands.c). */
bool iron_borrow_operand_round_reads_after(const Iron_BorrowSummaries *table,
                                           const Iron_Node *decl, const Iron_Node *loop,
                                           const Iron_Node *call);

/* Is the variable of `loop`, or a view of its element, named in `e`: the
 * body of a lambda that a call written in the loop runs. Such a lambda that
 * names neither reads the element only through what its call is given, and
 * the call that runs it is the one to ask about (#2726). True when it is not
 * known. */
bool iron_borrow_operand_round_named_in(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                        const Iron_Node *loop, const Iron_Node *e);
/* A method signature of an interface, with or without a default body. */
bool iron_borrow_operand_is_signature(const Iron_Node *decl);
/* The name of the interface `decl` is a method signature of; NULL for any
 * other declaration. */
const char *iron_borrow_operand_signature_interface(const Iron_Node *decl);
void iron_borrow_operand_implementations(const Iron_BorrowSummaries *table, const Iron_Node *sig,
                                         const Iron_Node ***out);

/* What `decl` changes, as the `//iron:changes` line of a library stub
 * states it (arena-owned): `none`, `all`, or the items. The spelling of
 * every type the line names is appended to `types` (stb_ds, no doubles).
 * NULL for a declaration that is no function or method. */
const char *iron_borrow_operand_changes_text(const Iron_Node *decl, Iron_Arena *arena,
                                             const char ***types);

/* What the writer and the reader of a `//iron:clashes` line
 * (borrow_structural.c, #1770) take from here: a type as `{T}` (false when a
 * stub cannot name it), the same read back, a global a stub declares, the
 * text of the line above `decl` (NULL when there is none, or the stub is of
 * an older format), and the arena what is read is kept in for the program. */
bool iron_borrow_stub_type_text(Iron_StrBuf *sb, const struct Iron_Type *t, Iron_Arena *arena,
                                const char ***types);
bool iron_borrow_stub_type_read(const char *file, const char **at, const struct Iron_Type **out);
const Iron_Node *iron_borrow_stub_global(const char *file, const char *name, size_t len);
const char *iron_borrow_stub_clashes_line(const Iron_Node *decl);
/* Is it a function of a library, with a body there, whose stub says what it
 * holds, calls and changes (format 11)? */
bool iron_borrow_stub_states_calls(const Iron_Node *callee);
Iron_Arena *iron_borrow_stub_arena(void);

/* The `//iron:clashes` line of `decl` (borrow_structural.c), as
 * iron_borrow_operand_changes_text() gives the other one. */
const char *iron_borrow_structural_clashes_text(const Iron_Node *decl, Iron_Arena *arena,
                                                const char ***types);
/* The line for the library as a whole: its global handles to an object of
 * their own; NULL when it has none. */
const char *iron_borrow_structural_fresh_text(Iron_Arena *arena);
/* Reads every such line of the program: E0382 for one that cannot be read. */
void iron_borrow_structural_stub_check(Iron_Arena *arena, Iron_DiagList *diags);

/* The same for what the `drop` and `copy` blocks of the program change
 * away from the value they are run for, all of them together: NULL when
 * that is nothing. */
const char *iron_borrow_operand_blocks_text(Iron_Arena *arena, const char ***types);

bool iron_borrow_operand_writes_same(const Iron_OperandWrite *a, const Iron_OperandWrite *b);
uint64_t iron_borrow_operand_writes_hash(const Iron_OperandWrite *list);
/* The lists of the functions and lambdas `decl` hands to a function it was
 * given (IRON_OPW_PASSES), and of those these hand on: a caller of `decl`
 * reads them, and names none of them. */
uint64_t iron_borrow_operand_passed_hash(const Iron_Node *decl);

/* The table of borrow_structural.c: what `decl` changes (stb_ds, owned by
 * the table). */
const Iron_OperandWrite *iron_borrow_structural_writes_of(const Iron_Node *decl);
/* Can a value of type `t` hold, at any depth, a value of a type that holds
 * itself (borrow_structural.c)? */
bool iron_borrow_type_holds_itself(const struct Iron_Type *t);
const Iron_Program *iron_borrow_structural_program(void);
/* The summaries that table was made with. */
const Iron_BorrowSummaries *iron_borrow_structural_summaries(void);

/* B3: an operand that names a place is not changed by a later operand of
 * the same operation, nor an argument lent by value by the callee itself
 * (borrow_operands.c). */
void iron_borrow_rule_operands(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                               Iron_Arena *arena, Iron_DiagList *diags);
void iron_borrow_structural_set_program(const Iron_Program *program);

/* The value a place of interface type holds (#2124, borrow_operands.c):
 * the places of one function that the loan rules watch, and the nodes that
 * may give one of them another value. */
typedef struct Iron_PayloadWatch Iron_PayloadWatch;
typedef enum {
    IRON_PAYLOAD_ASSIGNED,        /* the place, or a place around it, is assigned here */
    IRON_PAYLOAD_MOVED,           /* `take()`, or a method that moves the elements of its array */
    IRON_PAYLOAD_CALLEE,          /* `callee` may assign it (`cause`: where) */
    IRON_PAYLOAD_FUNCTION_VALUE,  /* a function value that is run here may assign it */
    IRON_PAYLOAD_FREED            /* the object the place is in is freed */
} Iron_PayloadEndKind;
typedef struct {
    int                  place;
    Iron_PayloadEndKind  kind;
    const Iron_Node     *at;
    const Iron_Node     *callee;
    Iron_Span            cause;
    bool                 other;   /* through another name the place may have */
    bool                 around;  /* a place the watched one is a part of is written */
} Iron_PayloadEnd;
typedef void (*Iron_PayloadEndFn)(void *ctx, const Iron_PayloadEnd *end);
/* Is the body of this lambda, written as an argument, read by the caller
 * where it is written? */
typedef bool (*Iron_PayloadLambdaFn)(void *ctx, const Iron_Node *lambda);
Iron_PayloadWatch *iron_payload_watch_new(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                                          Iron_Arena *arena);
void iron_payload_watch_free(Iron_PayloadWatch *w);
/* The number of the place `e` names (the same for the same place), or -1
 * when it names none. */
int iron_payload_watch_place(Iron_PayloadWatch *w, const Iron_Node *e);
/* The place a summary says a pointer is into (Iron_BorrowInto), named from
 * the argument `arg` of the call; -1 when it has no name here. */
int iron_payload_watch_into(Iron_PayloadWatch *w, const struct Iron_BorrowInto *in,
                            const Iron_Node *arg);
/* The watched place as the summary of `decl` states it; false when no
 * caller of `decl` can name it. `to` and `field` are the caller's to fill. */
bool iron_payload_watch_named(const Iron_PayloadWatch *w, int place, const Iron_Node *decl,
                              struct Iron_BorrowInto *in);
/* The place as it is written: `h.sh`. */
/* Does the watched place lie in the local or parameter `decl`, and not
 * behind a pointer or a handle it holds? */
bool iron_payload_watch_inside(const Iron_PayloadWatch *w, int place, const Iron_Node *decl);
/* The field of its root the watched place is in, or NULL. */
const char *iron_payload_watch_field(const Iron_PayloadWatch *w, int place);

const char *iron_payload_watch_text(const Iron_PayloadWatch *w, int place);
/* Every watched place the node `n` itself (not the nodes under it, but
 * the body of a lambda written as its argument that `followed` denies, and
 * the body of a task) may give another value. */
void iron_payload_watch_node(Iron_PayloadWatch *w, Iron_Node *n, Iron_PayloadLambdaFn followed,
                             Iron_PayloadEndFn hit, void *ctx);
/* Every watched place that the `drop` blocks of the local `decl` may give
 * another value where its block ends. */
void iron_payload_watch_dropped(Iron_PayloadWatch *w, const Iron_Node *decl, Iron_PayloadEndFn hit,
                                void *ctx);

#endif
