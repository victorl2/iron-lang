/* borrow_handles.h: whose object a handle under another name shares (#3664). */
#ifndef IRON_BORROW_HANDLES_H
#define IRON_BORROW_HANDLES_H

#include "analyzer/borrow_summary.h"
#include "analyzer/types.h"

/* Can a write through a handle matter to the thread rule at all? Only when
 * the program has a global that can be written or that holds a handle, or
 * is a library, whose consumers may have one. Asked once for a program. */
bool iron_borrow_handles_matter(const Iron_Program *program);
/* Does a function that another may call send objects on a channel? What it
 * sends, and what it takes out, are then the caller's to know (`sends`,
 * `receives`), in a program with no such global too (#3962). */
bool iron_borrow_channel_sends_matter(const Iron_Program *program);

/* Adds to the summary `own` of `decl`, a function or a method with a body,
 * what its body does with handles it was given or read from globals: the
 * globals and the parameters whose shared objects it writes under another
 * name, and where it hands them on. Reads the summaries of its callees;
 * facts are only added. True when one was. */
bool iron_borrow_handles_infer(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowSummary *own, Iron_Arena *arena);

/* Every write in the body of `decl` of an object a global holds or shares
 * whose place does not name the global: `at` is the assignment or the call
 * that makes it, `name` the global as the program names it. */
typedef void (*Iron_BorrowHandleWrite)(void *ctx, const Iron_Node *at, const Iron_Node *global,
                                       const char *name);
void iron_borrow_handle_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowHandleWrite write, void *ctx);

/* The same, with what `decl` does by the functions it gives to others (#3699).
 * `result`: a call writes what a function returns that `decl` was given:
 * `ap(k)`, where `k` is, or holds, the function and `param` the parameter it
 * came in. `within`: the write may be of any object reached from the result,
 * not only of the one it is a handle to. `read`: a call that is given a
 * function reads what that one hands out of the global, on the way `way`.
 * `received`: it uses an object of that name ("": any) that came out of a
 * channel of `param`, or of a global (NULL). */
typedef struct {
    Iron_BorrowHandleWrite write;
    void (*result)(void *ctx, const Iron_Node *at, const Iron_Node *param, bool within);
    void (*read)(void *ctx, const Iron_Node *at, const Iron_Node *global, const char *name, const char *way);
    void (*received)(void *ctx, const Iron_Node *at, const Iron_Node *param, const char *name, bool write);
    void *ctx;
} Iron_BorrowGivenUses;
void iron_borrow_given_uses(const Iron_Node *decl, const Iron_BorrowSummaries *table, Iron_Arena *arena,
                            const Iron_BorrowGivenUses *uses);

/* Does the callee of summary `s` give a handle of its global `g` to the
 * function it is given in `slot`? */
bool iron_borrow_global_given_to(const Iron_BorrowGlobal *g, int slot);
/* What a call sends by the function values it runs, or that its callee runs
 * for it (#3969, #4022): the function called is a value (`h.f(ch, x)`), or one
 * it is given is or holds it (`run(put, ch, x)`, `run(Hook(put), ch, x)`).
 * `value`: what goes, NULL for an object of a global. `channel`: the one it goes
 * on, NULL for that of a global. `callee`: the function that sends, NULL when it
 * is not known. A lambda of the function around the call that the call names is
 * read where it is written. */
typedef struct { const Iron_Node *value, *channel, *callee; } Iron_BorrowValueSend;
/* Does the `init` leave no function in the new object but those it is given? */
bool iron_borrow_init_keeps_given(const Iron_BorrowSummaries *table, const Iron_Node *init);
/* What the function values in the body of `decl` may be. NULL without one: every
 * value that does not show its function may then be any of its type. */
typedef struct Iron_BorrowFnValues Iron_BorrowFnValues;
Iron_BorrowFnValues *iron_borrow_fn_values_read(const Iron_Node *decl, const Iron_BorrowSummaries *table);
void iron_borrow_fn_values_free(Iron_BorrowFnValues *held);
/* (stb_ds, added to `*out`) */
void iron_borrow_value_sends(Iron_BorrowFnValues *held, const Iron_BorrowSummaries *table,
                             const Iron_Node *call, Iron_BorrowValueSend **out);
/* Can it send anything? A quick answer that needs no walk: yes when not sure. */
bool iron_borrow_may_send_by_value(const Iron_BorrowSummaries *table, const Iron_Node *call);
/* Is a value of the type a channel of what threads may share, or does it lead
 * to one? */
bool iron_borrow_type_has_channel(const Iron_Type *t);
/* What a call reads through the handles in the values it is given (#3852):
 * the receiver or an argument, and the way from it to a handle whose object
 * is read, as in the `reads` of a parameter. */
typedef struct {
    const Iron_Node *value;
    const char      *way;
} Iron_BorrowCallRead;
/* (stb_ds, added to `*out`; the ways are the summaries' or in `arena`) */
void iron_borrow_call_reads(const Iron_BorrowSummaries *table, const Iron_Node *call, Iron_Arena *arena,
                            Iron_BorrowCallRead **out);
/* What a call does to the objects it takes out of a channel that a value it is
 * given is or leads to (NULL: one of a global), by the name of their type
 * ("": any): #3898. A callee that does not say writes them. */
typedef struct {
    const Iron_Node *value;
    const char      *name;
    bool             write;
    bool             given;    /* by a function that the caller of the function around the call gave it */
} Iron_BorrowCallReceived;
/* (stb_ds, added to `*out`; the names are the summaries') */
void iron_borrow_call_received(const Iron_BorrowSummaries *table, const Iron_Node *call,
                               Iron_BorrowCallReceived **out);
/* Is it known that the call writes no object through a handle in what it is
 * given, beyond the handle that an argument is (#3872)? */
bool iron_borrow_call_leaves_shared(const Iron_BorrowSummaries *table, const Iron_Node *call);
/* The same of the function `f`, by its summary. */
bool iron_borrow_function_leaves_shared(const Iron_BorrowSummaries *table, const Iron_Node *f);
/* The type at the end of a way that names each step; NULL when the types
 * do not show it. */
const Iron_Type *iron_borrow_way_type(const Iron_Type *t, const char *way);
/* What a way calls the object of a handle, in `m.*Cell`; "" when it has no
 * name there. */
const char *iron_borrow_object_name(const Iron_Type *t);

#endif /* IRON_BORROW_HANDLES_H */
