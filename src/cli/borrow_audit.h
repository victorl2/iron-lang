#ifndef IRON_CLI_BORROW_AUDIT_H
#define IRON_CLI_BORROW_AUDIT_H

#include <stdbool.h>

struct Iron_BorrowResult;
struct Iron_Node;

/* Whether a build carries the borrow audit's stamp table: `--borrow-audit`
 * (flag), or IRON_BORROW_AUDIT set to anything but 0 in the environment, so
 * that a test harness turns it on for every build it makes. */
bool iron_borrow_audit_requested(bool flag);

/* The C to append to a native program: the table of its Iron functions
 * and their stamps, installed before main (iron_borrow_audit_install).
 * tests are the declarations of a test build's tests in the order the
 * test main numbers them. malloc'd; NULL when there is nothing to add. */
char *iron_borrow_audit_table(const struct Iron_BorrowResult *result,
                              const struct Iron_Node *const *tests, int test_count);

#endif /* IRON_CLI_BORROW_AUDIT_H */
