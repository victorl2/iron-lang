/* borrow_contract.h — committed borrow-check contracts (#1134, manual
 * 6.9.17).
 *
 * A package may keep `iron.borrow` next to its `iron.toml`: one line for
 * each public function, method and `init` of the package, with the stamp
 * and the summary its build inferred, in the syntax of a library stub
 * (borrow_stub.h):
 *
 *     # Borrow-check contracts of the public functions of this package.
 *     # Written by `iron check --update-contracts`: commit it, do not edit it.
 *     format 4
 *     rules 95
 *
 *     Slot.set(x: *P) verified full: x>self
 *     total(a: *P, b: *P) verified full
 *
 * The compiler writes it (`iron check --update-contracts`); nobody does by
 * hand. When it is read:
 *
 * - a call into a function of the package from another package (a
 *   vendored package calling it, or the package calling a vendored one
 *   that has a contract file) reads the contract instead of the inferred
 *   summary, and so does a call from another file of the same package
 *   when the package sets `contracts = "files"`;
 * - a body whose inferred summary or stamp goes beyond its contract is an
 *   error at that function (E0390), whichever command runs;
 * - a contract that says more than the body does, a public function with
 *   no contract, a contract for no public function, and a file written by
 *   other borrow rules make the file out of date: an error under `check`
 *   (E0391), a warning otherwise (W0625). A file of other rules is not
 *   used at all.
 *
 * Without a file nothing changes: every call reads the inferred summary.
 * The configuration is per thread, like borrow_config.h. */
#ifndef IRON_BORROW_CONTRACT_H
#define IRON_BORROW_CONTRACT_H

#include "analyzer/borrow.h"
#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdbool.h>

/* The format of the file: the summary syntax of the library stub format it
 * shares (IRON_STUB_BORROW_VERSION), and the borrow rules that wrote it
 * (IRON_BORROW_RULES_VERSION). */
#define IRON_BORROW_CONTRACT_FILE "iron.borrow"

/* Back to no contract at all. */
void iron_borrow_contract_config_reset(void);

/* The package being built keeps its contracts in `path`, which need not
 * exist when they are being written. */
bool iron_borrow_contract_config_set_own(const char *path);

/* Calls between files of the package being built read contracts too. */
void iron_borrow_contract_config_set_files(bool files);

/* Write the package's contracts from this build instead of checking them. */
void iron_borrow_contract_config_set_update(bool update);

/* An out-of-date contract file is an error (`check`), not a warning. */
void iron_borrow_contract_config_set_stale_error(bool error);

/* `<prefix>=<file>`: the vendored package whose files start with `prefix`
 * keeps its contracts in `file`. */
bool iron_borrow_contract_config_add_path_arg(const char *arg);

/* Is any contract file configured? */
bool iron_borrow_contract_config_active(void);

/* The package a file belongs to: 0 for the package being built, a
 * positive number for a vendored package with a contract file, -1 for the
 * standard library and library stubs, -2 for other vendored code. */
int iron_borrow_contract_package_of(const char *filename);

/* Reads the contract files and gives each public function its contract
 * (iron_borrow_summaries_set_contract). Before summaries are inferred. */
void iron_borrow_contracts_load(Iron_Program *program, struct Iron_BorrowSummaries *summaries,
                                Iron_Arena *arena, Iron_DiagList *diags);

/* After the load: does the next step read what a function reaches
 * (borrow_reach.c)? True when a contract was read or the file is written. */
bool iron_borrow_contracts_compare(void);

/* Once every stamp is known: compares each body with its contract, or
 * writes the package's file when updating. `clean`: no error came before
 * the borrow pass, so the summaries are worth comparing or writing. */
void iron_borrow_contracts_check(Iron_Program *program, const Iron_BorrowResult *result,
                                 Iron_Arena *arena, Iron_DiagList *diags, bool clean);

#endif /* IRON_BORROW_CONTRACT_H */
