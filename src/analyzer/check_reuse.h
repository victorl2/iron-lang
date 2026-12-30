/* check_reuse.h: which functions `ironc check` need not look at again (#3515).
 *
 * The passes after type checking that look at one function at a time report
 * nothing for nearly every function of nearly every check. What a package
 * check keeps, in the directory of its borrow table, is only that: a set of
 * 128-bit keys, each saying "these passes had nothing to report about a
 * function with this key". A function whose key is in the set is left out of
 * those passes. No message is ever kept, so none can come back wrong: a
 * function with anything to say is always looked at.
 *
 * The key names everything those passes could have read:
 *   - the text of the function and of every declaration that text leads to:
 *     each word of it stands for every declaration of that name in the whole
 *     program, whatever it means there, and the words of those declarations
 *     are followed in turn, bodies included. A type leads to its patches and
 *     methods, an interface to what implements it;
 *   - what applies without being named: imports, patches of library types,
 *     methods of every list, `drop` and `copy` blocks, the stubs of
 *     libraries, declarations that share a name with one of the standard
 *     library;
 *     (An interface value may be of a type that is added elsewhere, and
 *     replacing it runs the `drop` blocks of what that type holds; a function
 *     value may have captured a value of any type.)
 *   - for a function that leads to a task, the whole program: the thread
 *     rule asks what every other function does;
 *   - the standard library's text, the command line, the files it names, the
 *     package's iron.toml, the IRON_ variables, the directory, and this
 *     compiler.
 * tests/integration/check_reuse_parts.py takes each of these away in turn and
 * wants an edit to come out wrong; it names the few parts that no edit can
 * need, which stay as caution.
 *
 * Names are followed by their spelling, before anything is resolved, so the
 * key can only cover too much. One thing is not followed: a method name does
 * not lead to the library's types that have such a method, since the type of
 * what it is called on is reached by its own name (make_keys). Whatever it cannot tell (a declaration the
 * compiler made, a program that did not parse) is not kept and not reused.
 *
 * Summaries, effects, captures, the capability check, reachability and
 * everything before them run for every function, always.
 *
 * Off with --no-cache, --no-borrow-cache, IRON_NO_CACHE=1 or
 * IRON_CHECK_REUSE=off. IRON_CHECK_REUSE=verify looks at every function and
 * fails if one whose key is in the set has something to say.
 * IRON_CHECK_REUSE_TRACE=1 prints the counts, =names also the program's
 * functions that are looked at. */
#ifndef IRON_CHECK_REUSE_H
#define IRON_CHECK_REUSE_H

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "parser/decl_text.h"

#include <stdbool.h>
#include <stddef.h>

/* The command line, set by ironc before `check` runs. */
void iron_check_reuse_command(int argc, char **argv);

/* One check: its library text is source[0 .. library_len). Does nothing
 * when reuse is off. */
void iron_check_reuse_open(const char *source_path, const char *source, size_t library_len);
/* Is one open? The parser then notes the texts it needs. */
bool iron_check_reuse_wanted(void);
/* Before the first of the passes: finds the functions to leave out. Starts
 * over when the program is analyzed again. */
void iron_check_reuse_begin(Iron_Program *program, const Iron_DiagList *diags);
/* After the last: what was reported since counts for functions that share
 * their text with another (generic instances). */
void iron_check_reuse_end(const Iron_DiagList *diags);
/* Keeps what was learned when the check had no error, and closes. False when
 * a verifying check found a key that was wrong. */
bool iron_check_reuse_close(const Iron_DiagList *diags);

/* The identity of this compiler. False when it has none to tell. */
bool iron_check_reuse_compiler(Iron_Digest *compiler);

/* The programs analyzed from here on are slices (check_ifaces.h): their texts
 * are noted, the table is not used and nothing of them is kept. */
void iron_check_reuse_slices(bool on);
/* What every key of this check stands on (the library, the command line and
 * the rest), and the directory of the table. False when reuse is off. */
bool iron_check_reuse_config(Iron_Digest *config, const char **dir, int *argc, char ***argv);
/* Does a function of the analyzed program, not of the library, lead to a
 * task? True when that is not known. */
bool iron_check_reuse_any_task(void);

/* Does the table take the place of the borrow table in this check? */
bool iron_check_reuse_active(void);

/* In a pass, with each declaration in turn: true to leave it out. What is
 * reported from there to the next call belongs to `decl`; NULL ends it. */
bool iron_check_reuse_skip(const Iron_Node *decl, const Iron_DiagList *diags);
/* For the pass that compares the parallel loops of the whole program at its
 * end: leaves out only a function that leads to no task. */
bool iron_check_reuse_skip_taskless(const Iron_Node *decl, const Iron_DiagList *diags);
/* For a pass that reports later: is `decl` left out, and it has something
 * to say. */
bool iron_check_reuse_held(const Iron_Node *decl);
void iron_check_reuse_told(const Iron_Node *decl);

#endif /* IRON_CHECK_REUSE_H */
