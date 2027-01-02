/* borrow_stub.h — stamps and summaries in library stubs (#965).
 *
 * A `type = "lib"` package is consumed through its generated `.iron-stub`,
 * which has no bodies. The library's own build writes, above every public
 * function and method of the stub, what the checker found for it:
 *
 *     -- iron-stub-borrow: 6
 *     //iron:stamp verified
 *     //iron:summary &self>result
 *     pub func first() -> *Int {
 *     }
 *
 * so a consumer checks a call into the library as it checks a call into its
 * own code, and reports the function with the stamp its library gave it.
 * The summary line is read by borrow_summary.c like any declared summary.
 *
 * Format 2 adds, above a public object, the blocks the compiler runs for a
 * value of the type without a call being written, which the stub does not
 * otherwise show:
 *
 *     //iron:stamp drop verified full
 *     //iron:stamp hash unverified
 *     pub object Handle {
 *
 * `drop` and `copy` stand for the type's own block and for those of every
 * private type of the library reached through its fields (the worst of
 * them; a private type the stub declares has its own lines too, #1430); `hash` and `equals` for a method of that name that is not public.
 * They are comments to the code generator: a consumer does not come to
 * know the block, only what strict mode needs (borrow_reach.c).
 *
 * Format 3 adds the summary items `writes(a)`, `result>a` and
 * `replaces(a>b)`. Its stamps and blocks are those of format 2, and a stub
 * of format 2 is read as before; a compiler that reads up to format 2
 * takes a stub of format 3 as one it cannot read. Format 4 adds task(a),
 * task(T), task-field(O.f) and task-interface(I). Format 5 adds the
 * checked capabilities (analyzer/caps.h): `//iron:caps <list>` above every
 * public function and method, `none` included, and
 * `//iron:caps blocks <list>` above a public object whose blocks have any.
 * Before format 5 a function has every capability. Format 6 requires the
 * return type in each function type printed in the stub. Format 7 adds
 * `//iron:changes` above every function, method, `init`, `drop` and `copy`
 * block and interface method: the places the function changes, which the
 * operand rule reads (borrow_operands.c, #1635), and after the last
 * declaration the function `__iron_changes_types_<package>`, whose parameters are
 * the types those lines name, and before the first declaration the
 * function `__iron_changes_blocks_<package>` under the line of what the
 * library's `drop` and `copy` blocks change (those of types the stub does
 * not declare included; absent when that is nothing). A declaration
 * without the line, in a stub of any format, may change anything.
 *
 * Format 8 adds to that line the places a function lends to a call of its
 * own while a function it is given runs (`lends(N)PLACE`, #1534). A stub
 * of format 7 does not say: its functions lend any place.
 *
 * A place of that line may be followed by `~`: what is replaced there
 * frees nothing and runs a `drop` block, which the variable of a `for` loop
 * alone minds (#2392). A compiler that does not know the mark cannot read
 * the line, and the function may change anything.
 *
 * Format 10 adds what a function holds of a list it is given a view of
 * while it makes a change (`while=CHANGE held(o)PLACE`), and the views it
 * gives to a function it is given (`gives(N:S)PLACE`), which the call
 * that gives the view compares (#2734); a view type may be named in a
 * place. In a stub of an older format a function that has a view parameter
 * holds any place while it makes any change.
 *
 * Format 11 adds `//iron:clashes` above every function, method and
 * interface method that has something to say in it: the lists and the views
 * the function holds under one name while it makes a change under another or
 * runs a function it is given (Clash and Loops in borrow_structural.c,
 * #1770, #1760). A consumer places them at a call as it does those it reads
 * from a body. A declaration without the line has none, and in a stub of an
 * older format nothing is said: the call is accepted, as it was.
 *
 * Format 12 adds the functions a function gives to a function it is given
 * (`passes(N:S)param(M)`, #2991). In a stub of an older format a function
 * with a parameter that is a function of functions gives it any.
 *
 * Format 13 adds the summary items for handles (#3664): `changes(a)`,
 * `writes-shared(a)`, `writes-within(a)`, `hands(a>result)`,
 * `hands-part(a>b)` and `globals(o: g)`, `globals(h: g)`. In a stub of an
 * older format a function says nothing of the objects behind the handles
 * it is given: a call of it is accepted, as it was.
 *
 * Format 14 adds the summary items `task-reads(T)`, `task-writes(T)`,
 * `task-locked(T)`, and `result-reads(T)`, `result-writes(T)`,
 * `result-locked(T)` (#2555). In a stub of an older
 * format nothing is said: the call is accepted, as it was.
 *
 * Format 15 adds `//iron:stamp` above every global that holds a function,
 * itself or inside its value (#3420): the stamp of its initializer, with
 * ` full` when every function the global may hold is verified and reaches
 * only such functions. In a stub of an older format nothing says so, and the
 * global counts as holding one that is not verified.
 *
 * Format 16 names the archive in a clash on a global of another library,
 * `extern(NAME)in(PACKAGE)`, even when the global is private (#3767).
 *
 * Format 17 marks the getter of a public function field with
 * `//iron:callback_getter` so a client can call the stored function (#1835).
 *
 * Format 27 adds a `//iron:summary` above a `drop` or a `copy` block and
 * above `__iron_changes_blocks_<package>`, there for the blocks a consumer
 * does not see (of a private type, of what a lambda captures): the tasks it starts, the globals
 * it uses and, as `touches(r)` or `touches(w)`, whether it reads or writes
 * an object its value reaches through a handle (#3684). A block without the
 * line does none of that. It adds the function `__iron_changes_code_<name>`
 * under the line of what the functions a public global holds start (#3673).
 * In a stub of an older format a block may write what its value reaches,
 * and starts nothing.
 *
 * Format 46 marks with `round,` a clash of a loop that is held for its
 * element alone, against a change made through an interface, and with
 * `,unread` a loop that is done with its variable when it runs the function
 * it is given (#2856).
 *
 * Format 47 says which `for` loops of a function are running while it calls
 * the function it is given with places it names: a clash `for(..)` with
 * `runs(N) run_with[..]`, or with `calls[..] held[..]` for a list of its own
 * (`table,` when that is a map or a set), and `loop(N,given)` for a loop over
 * what lies behind a global handle that a callee was given (#2130).
 *
 * Format 49 adds what the thread rule asks of tensors (#4184): `updates(a)`, a
 * layer in it may update the statistics it keeps; `locked(a)`,
 * `locked-writes(a)`, `unlocked(a)`, `unlocked-writes(a)`, `open(a)`,
 * `open-writes(a)` and `hands-locked(a>b)`, what is done with the tensors
 * behind a lock or a channel of `a`; and the task fact name
 * `MlTensorOwner.result`. In a stub of an older format nothing is said: the
 * call is accepted, as it was.
 *
 * Format 48 adds the summary items `into(self.a>result)`, `reads(self.p)`,
 * `reads-late(self.p)`, `sets(self.p)` and `reads(none)` (#2278). In a stub of an older
 * format nothing is said: a pointer into the value of an interface place
 * that a function of the library hands out is not followed, as it was.
 *
 * Format 50 adds the tensors that a function reaches without being given them
 * (#4196). Of a parameter: `runs(a)`, `adds-gradients(a)` and `gradient(a)`,
 * the three with `-locked`, `writes-now(a)`, `uses-now(a)`, `gains(a)`,
 * `hands-run(a>b)`, `hands-caught(a>b)`, both with `-locked`, and
 * `hands-graph(a>b)`; what the caller must see to: `apart(a)`, `beside(a>b)`,
 * `reads-given(a)` and `reads-given-each(a)`; of the result: `result-gains`,
 * `result-tangled` and `result-writes-given`; of a global, `tensors(g: ..)`
 * with the same words and `gets>i`, `gets-run>i` and `gets-caught>i`; and the
 * task fact names `MlTensorOwner.run`, `.gradient`, `.global`, `.locked` and
 * `.unlocked`. In a stub of an older format nothing is said: the call is
 * accepted, as it was.
 *
 * Format 51 adds what a function does with two locks, with a tensor it made
 * and with what a function value of another function does (#4205). Of a
 * parameter: `keeps-made(a)`, `sends-twice(a)`, `uses-sent(a)`,
 * `writes-sent(a)`, `relocks(a)`, `locks-tangled(a)`, `hands-gives(a>b)`,
 * `hands-gives-graph(a>b)`, `hands-adds(a>b)`, `hands-takes(a>b)`,
 * `sends-each(a)`, `gives-run(a)`, `uses-run(a)`, `writes-run(a)` and
 * `runs-field(a.f)`; what the caller must see to: `locks-apart(a)` and
 * `put-apart(a)`; of the result:
 * `result-locks-tangled`; of a global, the same words in `tensors(g: ..)`, and
 * of two globals `tensors-move(g>h)`. In a stub of an older format nothing is
 * said: the call is accepted, as it was. */
#ifndef IRON_BORROW_STUB_H
#define IRON_BORROW_STUB_H

#include "analyzer/borrow.h"
#include "parser/printer.h"
#include "hir/stdlib_origin.h"

/* The format this compiler writes and the newest it reads. A stub that
 * states a newer one is read as if it had no stamps and no summaries, with
 * one warning; a stub that states none is read as written. A stub of
 * format 1 states stamps but not the blocks of its types, which are then
 * unknown: never taken as verified. */
#define IRON_STUB_BORROW_VERSION 51
/* The first format that states what a `drop` or `copy` block touches. */
#define IRON_STUB_BLOCKS_FORMAT 27


/* `filename` is a library stub whose borrow hints this compiler cannot
 * read (a newer format). */
bool iron_borrow_is_library_stub(const char *filename);
bool iron_borrow_stub_unreadable(const char *filename);

/* Checks every `//iron:stamp` of the program (E0382: outside a stub,
 * malformed, stated twice) and warns once for each stub of a newer format.
 * Called once, before the stamps are read. */
void iron_borrow_stub_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

/* The stamp a stub declaration states. False when `decl` is not a
 * declaration of a readable stub or states none (or an invalid one): it is
 * then foreign, as a stub declaration always was. */
bool iron_borrow_stub_stamp(const Iron_Node *decl, Iron_BorrowStamp *stamp, bool *full);

/* Whether a stub that states stamps at all declares `decl`. */
bool iron_borrow_stub_states(const Iron_Node *decl);

/* A block the compiler runs for a value of a library type. */
typedef struct {
    const char      *block;   /* `drop`, `copy`, `hash`, `equals` */
    Iron_BorrowStamp stamp;
    bool             full;
} Iron_BorrowStubBlock;
#define IRON_BORROW_STUB_BLOCKS 4

/* The blocks an object declaration of a library stub states, into `out`;
 * their number. 0 when it states none, or is not a declaration of a stub
 * that carries stamps. -1 when the stub is of format 1: it has stamps, but
 * what its types run is not stated. */
int iron_borrow_stub_blocks(const Iron_Node *object_decl,
                            Iron_BorrowStubBlock out[IRON_BORROW_STUB_BLOCKS]);

/* For the printer: the hint lines of the functions in `result`, the check
 * of `program`. Both must outlive the printing, which ends with the
 * writer's `finish` (it is called by iron_print_pub_stubs_borrow). */
Iron_StubBorrow iron_borrow_stub_writer(const Iron_BorrowResult *result,
                                        const Iron_Program *program);

/* For check_ifaces.c, whose readers look at no stamp: each function is
 * written `unverified`, an object with no stamp, and a `drop` or `copy` block
 * with the lines of a function. */
void iron_borrow_stub_no_stamps(const Iron_StubBorrow *sb);

/* The types named by the lines written since the last call, which a reader
 * of the lines wants as the parameters of a function called
 * IRON_STUB_CHANGES_TYPES and something. Good until the next line. */
const char **iron_borrow_stub_types_taken(const Iron_StubBorrow *sb, int *count);

#endif /* IRON_BORROW_STUB_H */
