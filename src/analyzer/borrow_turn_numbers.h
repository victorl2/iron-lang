/* borrow_turn_numbers.h: loops that only calculate with numbers, run at once
 * (#3901). borrow_turn_run.c follows a program node by node with all that it
 * may hold, which is too slow for a loop of thirty thousand rounds. */
#ifndef IRON_BORROW_TURN_NUMBERS_H
#define IRON_BORROW_TURN_NUMBERS_H

#include "analyzer/borrow_summary.h"

#include <stddef.h>
#include <stdint.h>

struct Iron_Type;
struct Iron_Symbol;

/* Is `n` a number of the type? One that is not is left unknown. */
bool iron_turn_fits(const struct Iron_Type *t, long long n);
/* The name of a string by its bytes. */
uint64_t iron_turn_text_key(const char *s, size_t n);
/* A number as it is written, in the base ten. */
bool iron_turn_literal(const char *s, long long *n);
/* `x op y` in the type; false for what is not calculated here. */
bool iron_turn_calculated(int op, long long x, long long y, const struct Iron_Type *type, long long *n);
bool iron_turn_calculated_real(int op, double x, double y, const struct Iron_Type *type, double *is);
bool iron_turn_cut_off(double x, const struct Iron_Type *type, long long *n);
bool iron_turn_real_literal(const char *s, double *d);
/* `-x`, `~x` and `T(x)` in the type. */
bool iron_turn_changed_sign(long long x, const struct Iron_Type *type, long long *n);
bool iron_turn_complement(long long x, const struct Iron_Type *type, long long *n);
bool iron_turn_converted(long long x, const struct Iron_Type *type, long long *n);
/* `+` for `+=`, and so on; IRON_TOK_EOF for one that is not calculated. */
int iron_turn_plain_operator(int op);

/* ── What the loop finds outside ─────────────────────────────────────────── */

/* Where a number lies: a variable (`local`, with the caller's number `at`), or
 * the part `name` of the object `at`. */
typedef struct { bool local; int at; const char *name; } Iron_NumberPlace;

typedef enum {
    IRON_NUMBER_UNKNOWN,
    IRON_NUMBER_KNOWN,    /* `n`; a `Bool` is 0 or 1 */
    IRON_NUMBER_REAL,     /* `n`: the bits of a number with a point */
    IRON_NUMBER_OBJECT,   /* the object or the list `obj`, or a handle to it */
    IRON_NUMBER_MADE      /* what the loop left there: an object that it made (iron_turn_numbers_made of `n`) */
} Iron_NumberKind;
/* `count`: -1, or for a view so many elements of the list `obj` from `first` on. */
typedef struct { Iron_NumberKind kind; long long n; int obj; long long first, count; } Iron_NumberValue;

/* An entry of a map or a set. `key`: a number, 0 or 1 for a `Bool`, or the
 * name of a string (iron_turn_text_key). */
typedef struct { long long key; Iron_NumberValue v; } Iron_TableEntry;

/* An element of a list of numbers. `real`: it is known too, and `n` has the bits of a number with a
 * point; `known` is not set then, so that only who asks for it takes it for a number. */
typedef struct { long long n; bool known, real; } Iron_ListNumber;

/* What the caller is asked for, once each. An object has one number, whatever
 * way leads to it. The first two and `element` are false when what is there
 * may be read (as `v` says) and not written. */
typedef struct {
    void *run;
    bool (*variable)(void *run, const struct Iron_Symbol *sym, const struct Iron_Type *type, Iron_NumberPlace *p, Iron_NumberValue *v);
    bool (*field)(void *run, int obj, const char *name, const struct Iron_Type *type, Iron_NumberValue *v);
    /* An element of a list of objects or of lists, and how many it has (-1). */
    bool (*element)(void *run, int obj, int k, const struct Iron_Type *type, Iron_NumberValue *v);
    int  (*length)(void *run, int obj);
    /* A copy of what is in a list of numbers (stb_ds); false: not known. */
    bool (*numbers)(void *run, int obj, const struct Iron_Type *list, Iron_ListNumber **in);
    /* All that is in a map or a set (stb_ds); false: not known. */
    bool (*entries)(void *run, int obj, const struct Iron_Type *table, Iron_TableEntry **in);
    /* Was the element written since the loop that is run began? */
    bool (*changed)(void *run, int obj, long long k);
    /* What such a call gives (iron_turn_asks_sync). */
    bool (*waits)(void *run, const Iron_Node *call, Iron_NumberValue *v);
} Iron_NumberSource;

/* What the loop named, and left there. */
typedef struct { Iron_NumberPlace at; bool truth, real, written, known; long long n; } Iron_NumberLeft;   /* `real`: as IRON_NUMBER_REAL has it */
/* (A list, or a map or a set. `replaced`: it is another list. `entries`: stb_ds, the caller's to free.) */
typedef struct { int obj; const struct Iron_Type *type; bool table, written, replaced, known; const Iron_ListNumber *in; Iron_TableEntry *entries; } Iron_ListLeft;

typedef struct Iron_TurnNumbers Iron_TurnNumbers;

typedef enum {
    IRON_NUMBERS_NO,      /* it was not run: it may stop the program, or never end */
    IRON_NUMBERS_DONE,
    IRON_NUMBERS_LOST     /* it ends, and what it leaves is not known */
} Iron_NumbersEnd;

/* Reads a `for` over a range or a list, or a `while`; NULL when it does
 * anything else than to calculate with numbers that lie in variables, in
 * objects and in lists. It is run once. */
Iron_TurnNumbers *iron_turn_numbers(const Iron_BorrowSummaries *table, const Iron_Node *loop);
void iron_turn_numbers_free(Iron_TurnNumbers *t);

/* Runs it: a `for` from the round `from` on (from that element on). `left`: how many nodes may still
 * be looked at. */
Iron_NumbersEnd iron_turn_numbers_run(Iron_TurnNumbers *t, const Iron_NumberSource *source, long long from, long long to, long long *left);

/* The same for a loop that also does something else, which is where the rounds end that are
 * run: a `for` over a range, or a `while`. `alone`: to ask an atomic or a lock, and to sleep, is
 * nothing else (Iron_NumberSource.waits). */
Iron_TurnNumbers *iron_turn_numbers_part(const Iron_BorrowSummaries *table, const Iron_Node *loop, bool alone);
/* Is it a call that asks an atomic, a lock or an object with one, `f.get()`, `m.lock().get()`, `full(f)`,
 * and nothing that the loop sets? It gives the same in each round, for as long as nobody else does
 * anything. Also `g.get()`, where `val g = m.lock()` is in the loop. */
bool iron_turn_asks_sync(const Iron_Node *loop, const Iron_Node *call);
/* `m.lock()`, where the loop does not declare `m`. */
bool iron_turn_takes_lock(const Iron_Node *loop, const Iron_Node *call);
/* The lock that the guard `of` was made with, when that is a `val` with such a call. */
const Iron_Node *iron_turn_guard_of(const Iron_Node *of);
/* `Time.sleep(1)`: nothing comes of it. */
bool iron_turn_sleeps(const Iron_Node *call, const Iron_Node *decl);

/* Runs the rounds from `from` on. The first one that does something else, or for which it is
 * not told what it does; `to`: there is none. What is left is right only when all rounds were
 * run to their end (iron_turn_numbers_sure), so a second run ends before that one. For a
 * `while`, `from` is 0, and the rounds are counted. */
long long iron_turn_numbers_until(Iron_TurnNumbers *t, const Iron_NumberSource *source, long long from, long long to, long long *left);
bool iron_turn_numbers_sure(const Iron_TurnNumbers *t);

/* The numbers and the lists that it named (stb_ds; the lists have what is in
 * them until `t` is freed). */
void iron_turn_numbers_left(const Iron_TurnNumbers *t, Iron_NumberLeft **numbers, Iron_ListLeft **lists);

/* The field with this number of an object that the loop made; false after the
 * last one. One that is not among them is not known. */
bool iron_turn_numbers_made(const Iron_TurnNumbers *t, long long made, int field, const char **name, const struct Iron_Type **type, Iron_NumberValue *v);

/* The function that `map`, `filter`, `forEach` or `reduce` (`params`: 2) runs
 * for each number of a list, read and run like a loop over the list `obj`,
 * which has the same length all the time. `so_far`: that of `reduce`; else what each
 * call returned is put into `gives`, and the element after it into `in` (stb_ds). */
Iron_TurnNumbers *iron_turn_numbers_stage(const Iron_BorrowSummaries *table, const Iron_Node *fn, int params);
Iron_NumbersEnd iron_turn_numbers_each(Iron_TurnNumbers *t, const Iron_NumberSource *source, int obj, const struct Iron_Type *list, Iron_ListNumber *so_far,
                                       Iron_ListNumber **in, Iron_ListNumber **gives, long long *left);

/* ── Methods of a list of numbers ────────────────────────────────────────── */

typedef enum {
    IRON_LIST_LEN, IRON_LIST_SUM, IRON_LIST_CONTAINS, IRON_LIST_PUSH, IRON_LIST_POP, IRON_LIST_INSERT, IRON_LIST_REMOVE, IRON_LIST_CLEAR,
    IRON_LIST_SORT, IRON_LIST_REVERSE,
    IRON_LIST_OTHER
} Iron_ListMethod;

/* The method with this name and so many arguments. */
Iron_ListMethod iron_turn_list_method(const char *name, int args);
/* Does to `in` (stb_ds) what the method does; false when that stops the
 * program. `gives`: what it returns. */
bool iron_turn_list_run(Iron_ListMethod is, Iron_ListNumber **in, const struct Iron_Type *elem, const Iron_ListNumber *args, Iron_ListNumber *gives, long long *left);

#endif /* IRON_BORROW_TURN_NUMBERS_H */
