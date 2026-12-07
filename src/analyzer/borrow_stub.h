/* borrow_stub.h — stamps and summaries in library stubs (#965).
 *
 * A `type = "lib"` package is consumed through its generated `.iron-stub`,
 * which has no bodies. The library's own build writes, above every public
 * function and method of the stub, what the checker found for it:
 *
 *     -- iron-stub-borrow: 1
 *     //iron:stamp verified
 *     //iron:summary &self>result
 *     pub func first() -> *Int {
 *     }
 *
 * so a consumer checks a call into the library as it checks a call into its
 * own code, and reports the function with the stamp its library gave it.
 * The summary line is read by borrow_summary.c like any declared summary. */
#ifndef IRON_BORROW_STUB_H
#define IRON_BORROW_STUB_H

#include "analyzer/borrow.h"
#include "parser/printer.h"

/* The format this compiler writes and the newest it reads. A stub that
 * states a newer one is read as if it had no stamps and no summaries, with
 * one warning; a stub that states none is read as written. */
#define IRON_STUB_BORROW_VERSION 1

/* `filename` is a library stub whose borrow hints this compiler cannot
 * read (a newer format). */
bool iron_borrow_stub_unreadable(const char *filename);

/* Checks every `//iron:stamp` of the program (E0382: outside a stub,
 * malformed, stated twice) and warns once for each stub of a newer format.
 * Called once, before the stamps are read. */
void iron_borrow_stub_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

/* The stamp a stub declaration states. False when `decl` is not a
 * declaration of a readable stub or states none (or an invalid one): it is
 * then foreign, as a stub declaration always was. */
bool iron_borrow_stub_stamp(const Iron_Node *decl, Iron_BorrowStamp *stamp, bool *full);

/* For the printer: the hint lines of the functions in `result`. The value
 * points at `result`, which must outlive the printing. */
Iron_StubBorrow iron_borrow_stub_writer(const Iron_BorrowResult *result);

#endif /* IRON_BORROW_STUB_H */
