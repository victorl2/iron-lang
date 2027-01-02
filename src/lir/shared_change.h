#ifndef IRON_LIR_SHARED_CHANGE_H
#define IRON_LIR_SHARED_CHANGE_H

/* Which functions may change a place that is not their own (#2007).
 *
 * A function is handed its by-value arguments as they sit in the caller's
 * places: no copy, no retain. What it was lent stays good as long as the
 * place it was read from is not replaced. The place is the caller's, or
 * reachable from a global, a handle or an address: only a write to memory
 * that is not a local of the running function, or code this module cannot
 * see, can replace it.
 *
 * `true` for a function means it may, itself or through what it calls:
 *   - store a value that owns memory anywhere but in a local slot of its
 *     own (a global, a field behind `self`, a handle or a pointer, an
 *     element, a `var` parameter, a variable a closure shares);
 *   - drop or release a value it did not read from a local slot of its own;
 *   - run a `drop` or `copy` block, or drop a value whose type hides what
 *     dropping it runs (an interface value, a function value);
 *   - call a function value, an interface method, a foreign function, a
 *     function of a library, or a runtime function given anything but
 *     numbers, Booleans and strings;
 *   - spawn, await, or free.
 * `false` means none of these can happen while the function runs, so
 * whatever it was lent outlives the call. Every instruction kind and every
 * type not listed as harmless counts as a change: the table errs towards
 * `true`. A function missing from the map is `true`. */

#include "lir/lir.h"
#include <stdbool.h>

typedef struct { char *key; bool value; } IronLIR_SharedChangeEntry;

/* The table for every function of `module` that has a body. Free it with
 * iron_lir_shared_change_free. */
IronLIR_SharedChangeEntry *iron_lir_shared_change_compute(IronLIR_Module *module);
void iron_lir_shared_change_free(IronLIR_SharedChangeEntry *map);

/* The same table with one more change counted (#2336): a store, anywhere
 * but in a local slot of the function's own, of a value that is or holds
 * an optional, whether or not it owns memory. `false` for a function then
 * also means that no place that held a value when the function was called
 * is null while it runs: a call that is given the address of the value of
 * an optional place needs no pin on it (IronLIR_Instr.call.pin_opt_mask).
 * Every other way to leave a place null (`take()`, a list reversed or
 * changed by the runtime, a function value, a function without a body) is
 * a change in the table above already. Look up and free as that one. */
IronLIR_SharedChangeEntry *iron_lir_null_change_compute(IronLIR_Module *module);

/* The table the pin of a view over a call asks (#2963): the memory a view
 * may be of. The first table but for what releases none: a write through a
 * view of values that own nothing (numbers), taking a view of a list or a
 * bounded vector, and `index_of` on one. `iron_lir_instr_changes_viewed` asks
 * it of one instruction, as `iron_lir_instr_changes_shared` does the first. */
IronLIR_SharedChangeEntry *iron_lir_viewed_change_compute(IronLIR_Module *module);
bool iron_lir_instr_changes_viewed(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                   IronLIR_SharedChangeEntry *map, bool own_locals);
/* Whether `in` calls a method of a growable list that the runtime carries
 * out without running code of the program (#2483): the callee has no body,
 * and releasing or copying an element, or an argument, runs no `drop`
 * block and no code of an interface value or a function value. Such a
 * call writes its own list and nothing else, so it shortens no bounded
 * vector and leaves no optional null. */
bool iron_lir_list_call_runs_no_code(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in);
bool iron_lir_shared_change_lookup(IronLIR_SharedChangeEntry *map, const char *name);

/* Whether `in` of `fn` may change a place that is not a local of `fn`.
 * `own_locals` says a drop or a store that touches only a local slot of
 * `fn` is no change (the question a callee asks about what it was lent);
 * without it only a local String slot is left out (the question a pin on a
 * list asks: a local list may be the pinned one). */
bool iron_lir_instr_changes_shared(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                   IronLIR_SharedChangeEntry *map, bool own_locals);

/* The same table and the same question for a write of any kind (#2319):
 * a function that stores a number in a field of a global changes nothing
 * that owns memory, and still changes what a caller that lent the global
 * through a pointer reads there. `true` in the first table is `true`
 * here. */
IronLIR_SharedChangeEntry *iron_lir_shared_write_compute(IronLIR_Module *module);
bool iron_lir_instr_writes_shared(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_SharedChangeEntry *map, bool own_locals);

/* A function of the program's `extern` declarations: its code is C the
 * program links, not Iron's and not the runtime's. */
bool iron_lir_func_is_foreign(const IronLIR_Func *cf);

/* The same for a write that may land in memory a lent value shares with
 * the place it was read from, the elements of a list or the cell of a
 * `Box` (#2876): every write of the table above but a store to a variable
 * itself or to a field of a variable that is an object held in place,
 * whose bytes are static or on the stack. `true` in the first table is
 * `true` here. */
IronLIR_SharedChangeEntry *iron_lir_shared_bytes_compute(IronLIR_Module *module);
/* A function that is `false` in that table may still write through its
 * own `var` parameters (the place is the caller's to answer for): whether
 * this call gives one of them a place that is not the bytes of a variable
 * of `fn`. */
bool iron_lir_call_hands_shared_place(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in);
bool iron_lir_instr_writes_shared_bytes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                        IronLIR_SharedChangeEntry *map, bool own_locals);

/* The first table with one more write counted (#2490): one that may reach
 * the bytes of an implementor of an interface, whatever it stores. `false`
 * for a function then also means that an interface value reads the same
 * where it lies and out of a copy of its bytes while the function runs.
 * A write to a global, to an element of a list or to an object that is
 * neither an implementor nor a part of one is not counted for that. The
 * locals of the running function are its own. */
IronLIR_SharedChangeEntry *iron_lir_implementor_write_compute(IronLIR_Module *module);
bool iron_lir_instr_writes_implementor(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                       IronLIR_SharedChangeEntry *map);

/* The first table for the guard on the bytes a lent value lies in
 * (`$lent_guard`, #2390): only the release or the move of a value that is or
 * owns a part whose release runs code or gives a resource back (an object
 * with a `drop` block or declared `nocopy`, a lock, a channel, a file, an
 * interface value or a function value, for which this cannot be told).
 * Nothing else asks a guard: a function that is `false` in it can replace a
 * list of numbers behind a `var` parameter and still ends no guarded part
 * (#3478). `true` here is `true` in the first table.
 * `iron_lir_instr_releases_part` asks it of one instruction between a guard
 * and its end, where a local counts as any other place. */
IronLIR_SharedChangeEntry *iron_lir_part_release_compute(IronLIR_Module *module);
bool iron_lir_instr_releases_part(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_SharedChangeEntry *map);

/* The same for the buffer of a growable list of the objects `rows`: whether
 * calling a function may release, replace, grow or reorder such a list, or
 * release something that owns one. What starts or waits for a task, runs
 * code that is not known here, or releases a value whose end cannot be told
 * counts. A call that is lent an element of such a list needs to pin the
 * list only where its callee is `true` here (#3648). */
IronLIR_SharedChangeEntry *iron_lir_rows_change_compute(IronLIR_Module *module, const Iron_ObjectDecl *rows);

/* Whether a value of type `part` may lie in the bytes of a value of type `t`:
 * as the value, a field, an element of an array of fixed size or a bounded
 * vector, a payload. Errs towards `true`. */
bool iron_lir_type_holds_in_place(const Iron_Type *t, const Iron_Type *part);

/* An address a function was given, as the question whether the memory it lies
 * in may go: of a value of type `part`, which may lie in the cell of a `Box`
 * (#4368), and may be, or be a part of, one of the `pointed` values `Ptr.of`
 * was given in the program, each in the buffer of a list, in a `shared`
 * object or in the cell of a `Box` (#4372). A NULL type is any type. */
typedef struct {
    const Iron_Type *part;
    const Iron_Type **pointed;
    int pointed_count;
} IronLIR_CellAsk;

/* The same for that memory: whether calling a function may release or move
 * it, or release something that owns some. What starts or waits for a task, runs code that is not known
 * here, or releases a value whose end cannot be told counts.
 * `iron_lir_instr_releases_cell` asks it of one instruction; the end of a
 * local counts as any other. Used by cell_watch.c. */
IronLIR_SharedChangeEntry *iron_lir_cells_change_compute(IronLIR_Module *module, const IronLIR_CellAsk *ask);
bool iron_lir_instr_releases_cell(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  const IronLIR_CellAsk *ask, IronLIR_SharedChangeEntry *map);

/* Insert the questions whether the `Box` (or the list, or the `shared` object) the receiver or a `var` parameter of
 * a function lies in was freed while the function ran (cell_watch.c, #4368). */
void iron_lir_watch_cells(IronLIR_Module *module);

/* The table of `iron_lir_viewed_change_compute` for a view of bytes (`Bytes`,
 * #3508): only what may release, replace or move something that owns the
 * characters of a String or elements of one byte, or for which this cannot
 * be told. `iron_lir_instr_changes_bytes` asks it of one instruction a view
 * is held across, where the end of a value the function holds itself counts
 * as well. */
IronLIR_SharedChangeEntry *iron_lir_bytes_change_compute(IronLIR_Module *module);
bool iron_lir_instr_changes_bytes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_SharedChangeEntry *map);

/* Whether the copy a `val` binding makes of a value of type `t` only
 * retains what the value shares (a String, a function value, a handle, and
 * an object, tuple, optional or enum made of these and of numbers, with no
 * `copy` block): the copy is the same value and costs a count. Needs
 * IronLIR_Module.user_glue. */
bool iron_lir_copy_is_retain(IronLIR_Module *module, const Iron_Type *t);

/* Whether copying a value of type `t` runs code of the program (a `copy`
 * block) or code this module cannot see (an interface value). */
bool iron_lir_copy_runs_code(IronLIR_Module *module, const Iron_Type *t);

/* Whether dropping a value of type `t` runs code of the program (a `drop`
 * block) or code this module cannot see. A copy made for a call is dropped
 * after it, so such a value is not kept by a copy either (#2027). */
bool iron_lir_drop_runs_code(IronLIR_Module *module, const Iron_Type *t);
/* The same for an object given by its declaration (its drop glue). */
bool iron_lir_object_drop_runs_code(IronLIR_Module *module, const Iron_ObjectDecl *od);

/* Whether a value of type `t`, which a parameter borrows through a
 * pointer because it owns a `Box` (iron_type_lent_part), is lent as the
 * bytes it had when the operand was evaluated (#2319): the only parts of
 * it that may not be copied are `Box` cells, which the keep of a lent
 * value pins, and everything else in it is retained, pinned or plain.
 * The callee is then given the address of the kept bytes, not of the
 * caller's place. False for a value that holds a lock, a channel, a file,
 * an object declared `nocopy`, an object with a `copy` or a `drop` block
 * or an interface value: that one is lent where the caller keeps it.
 * Needs IronLIR_Module.user_glue. */
bool iron_lir_lent_by_copy(IronLIR_Module *module, const Iron_Type *t);

/* Whether a value of type `t` that is given by value is read by the
 * operation from a copy of its bytes while a list or the cell of a `Box`
 * it owns is read where the owner keeps it (#2876): an object, an
 * interface value, an enum or a tuple (or an optional or an array of
 * them) that holds one in its own bytes. The keep of such a value records
 * those elements for the statements that write them
 * (IRON_LENT_WRITE_CHECK), so it stays wherever something between it and
 * its end may write a place that is not the function's own, a number
 * included. Errs towards `true`. */
bool iron_lir_lent_shares_elements(IronLIR_Module *module, const Iron_Type *t);

/* The same question for a value that holds, in its own bytes, a part the
 * keep does not retain or pin: a lock, a channel, a file, an object
 * declared `nocopy`, an object with a `copy` or a `drop` block, an
 * interface value (#2420, operator decision of 2026-12-18 and 22). Such a
 * value is lent as the bytes it had when the operand was evaluated where
 * the bytes it was read from are guarded for the operation (`$lent_guard`
 * with the key of the keep: a part released there stops the program,
 * #2320, and so does an object declared `nocopy` changed there, #2391).
 * Where the place has no address a guard can name, the value is lent
 * where the caller keeps it, as before. False for a value that is itself
 * an object declared `nocopy`, a lock, a channel or a file: its parameter
 * borrows it. Never true together with iron_lir_lent_by_copy. */
bool iron_lir_lent_by_guarded_copy(IronLIR_Module *module, const Iron_Type *t);

/* A function is lent its by-value arguments. Where its body may change a
 * place that is not its own (the table above), each parameter marked in
 * IronLIR_Func.param_hold is held for the body: a handle is retained on
 * entry and released before every return; any other value gets the copy a
 * `val` binding makes, in the parameter's own slot, dropped before every
 * return (only values for which iron_lir_copy_is_retain holds are marked). A
 * function that changes nothing is left as it is, and its marks are cleared.
 * A parameter that every caller holds for as long as the call runs is not
 * held again (IRON_LIR_PARAM_HOLD_GIVEN, #3526), and the guard of a lock that
 * stays counts neither the lock nor the handle it gives out. `program` is
 * asked which functions are called unseen; without it none of this is done.
 * Runs once, on the functions as hir_to_lir flattened them,
 * before SSA construction. Returns the number of parameters held.
 *
 * The same run takes out the copies a caller made of an operand only
 * because the callee might change the place it was read from (calls marked
 * with IronLIR_Instr.call.hold_for, #2050), where that callee changes no
 * place that is not its own: the slot then holds the bits of the value it
 * was read from and owns nothing. */
int iron_lir_hold_lent_params(IronLIR_Module *module, const Iron_Program *program);

/* The tables iron_lir_callee_hold_stays reads, each computed when it is
 * first needed. Start from zero; iron_lir_callee_holds_free frees them. */
typedef struct {
    IronLIR_SharedChangeEntry *map;      /* changes a place that is not its own */
    IronLIR_SharedChangeEntry *writes;   /* writes a number in one */
    IronLIR_SharedChangeEntry *written;  /* writes into an implementor */
    bool                       computed; /* `map` is */
} IronLIR_CalleeHolds;

/* Whether the copy `in` of `fn`, which has a call.hold_for, stays in the
 * program: iron_lir_hold_lent_params takes out those that do not. A pass
 * before it that makes the slot of such a copy the owner of the value
 * (keep_move.c) has to clear hold_for, or the slot owns nothing (#4253). */
bool iron_lir_callee_hold_stays(IronLIR_Module *module, IronLIR_Func *fn, const IronLIR_Instr *in,
                                IronLIR_CalleeHolds *tables);
void iron_lir_callee_holds_free(IronLIR_CalleeHolds *tables);

/* Whether a value of type `t` is made of numbers and nothing else: a number,
 * an array of fixed size or an object of them, without a `drop` or `copy`
 * block. A change of one frees nothing, moves nothing and runs no code of
 * the program. Needs IronLIR_Module.user_glue. */
bool iron_lir_only_numbers(IronLIR_Module *module, const Iron_Type *t);

/* ── Where a write of another task may come first unseen (#3098) ─────────
 * What a call is lent by value shares its blocks with the place the caller
 * keeps it in. A write of another task there stops the program where an
 * `await`, the end of a pool or of a parallel `for`, or a message puts it
 * before what the call reads next (iron_lent_learn). A lock and an atomic
 * order the two as well and wait for no certain task, so a stop there would
 * depend on which thread was faster: the call is given a copy instead
 * (copy_lent_where_ordered in lir_optimize.c).
 *
 * The table says of every function with a body whether it, or anything it
 * calls, may take a `Mutex` or an `RWLock` or load an atomic. A function
 * value, a method of an interface and a foreign function count as one that
 * may; so does a wait for a task or a message in a program that has a lock
 * or an atomic, because the task waited for may have been let on by one
 * itself. A request to stop a task (`cancel()` of a TaskGroup) counts as an
 * atomic, and what notices one as a load of it. In a program without a task, or without a lock, an atomic and a
 * foreign function, nothing counts: iron_lir_instr_may_order is false. A
 * library, and a program that uses one, is taken to have them all. Only the
 * functions the program can run are asked: one of the standard library that
 * nothing calls, and the hooks of a type nothing uses, change nothing. */
typedef struct {
    IronLIR_Func *fn;         /* writes, or hands on by a pointer, */
    const Iron_Type *block;   /* an element or a cell of this type in what it was lent */
} IronLIR_LentWrite;
typedef struct { IronLIR_Func *key; bool value; } IronLIR_ReachedFunc;
typedef struct {
    IronLIR_SharedChangeEntry *map;
    IronLIR_ReachedFunc *reached;   /* the functions the program can run */
    IronLIR_LentWrite *written;  /* what iron_lir_lent_written_inside looks for */
    bool any;      /* the program has a task, and a lock, an atomic or a foreign function */
    bool waits;    /* it has a lock or an atomic: a wait may be let on by one */
    bool values;   /* a `drop` or `copy` block, `hash`, `equals` or `to_string` may order */
    bool pools;    /* it opens a Pool or a TaskGroup */
    bool cancels;  /* it asks a task to stop and one looks: a wait that ends early counts */
} IronLIR_OrderTable;
IronLIR_OrderTable iron_lir_order_compute(IronLIR_Module *module);
void iron_lir_order_free(IronLIR_OrderTable *table);
/* Whether a function that one of `uses` may run writes inside a value of type
 * `t` that it was lent, through a pointer (`v.b.unwrap().n += 1`), or hands such
 * a pointer on: the write is the caller's to see, so the value is lent and not
 * copied. `uses` are the operations of `fn` that read the value. */
bool iron_lir_lent_written_inside(IronLIR_Module *module, IronLIR_Func *fn, const Iron_Type *t,
                                  IronLIR_Instr **uses, const IronLIR_OrderTable *table);
/* Whether a value of type `t` is or holds in its own bytes (not in the
 * block of a list, a map or a `Box`) an object with a `drop` block or one
 * declared `nocopy`, or a file: what such an object owns only its own code
 * knows, and a copy of the bytes keeps none of it open. */
bool iron_lir_type_code_owned(IronLIR_Module *module, const Iron_Type *t);
bool iron_lir_instr_may_order(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                              const IronLIR_OrderTable *table);

/* Whether a value of type `t` is or holds in its own bytes an interface
 * value: directly, in an optional, a tuple, an array of fixed size, a
 * payload or a field. `seen` is NULL at the outermost call. */
bool iron_lir_type_holds_iface(const Iron_Type *t, Iron_TypeSeen *seen);

#endif /* IRON_LIR_SHARED_CHANGE_H */
