#ifndef IRON_BORROW_ELIDE_H
#define IRON_BORROW_ELIDE_H

#include <stdbool.h>
#include <stdio.h>

/* Dropping run-time checks in fully verified code (#1133, manual 6.9.16).
 *
 * A release build with `elide_checks = "on"` may drop a run-time pointer or
 * container check when three things hold:
 *
 *   - the function the check is in meets the function conditions, computed
 *     by borrow_reach.c in this build (Iron_BorrowFunc.elidable);
 *   - the function's result was computed in this build, not read from the
 *     stored results (Iron_BorrowFunc.loaded is false);
 *   - every rule the check stands for is eligible (this file).
 *
 * The eligibility of each rule is kept here, in the compiler, and nowhere
 * else: a rule becomes eligible only when it has no open gap
 * (docs/dev/BORROW-CHECK.md, #1110), the reference model (#1130) agrees
 * with the implementation on the fuzz corpus, and the run-time oracle
 * (#1124) has shown no disagreement over an agreed fuzzing history. A rule
 * whose gap is reopened becomes ineligible again. No rule is eligible yet,
 * so no build drops a check. */

typedef enum {
    IRON_BORROW_RULE_B1 = 0, /* a loan does not outlive its origin */
    IRON_BORROW_RULE_B2,     /* a consumed binding is dead */
    IRON_BORROW_RULE_B3,     /* no structural change while borrowed */
    IRON_BORROW_RULE_B4,     /* long-lived places hold only static loans */
    IRON_BORROW_RULE_B5,     /* raw memory stays in vouched functions */
    IRON_BORROW_RULE_B6,     /* initialization */
    IRON_BORROW_RULE_B7,     /* threads */
    IRON_BORROW_RULE_COUNT
} Iron_BorrowRule;

typedef struct {
    const char *id;        /* "B1" */
    const char *title;     /* what the rule says, in a few words */
    bool        eligible;
    /* Why it is not eligible: the open gaps, or what else it waits for.
     * NULL when it is eligible. */
    const char *blocked;
    /* `blocked` names programs the rule is known to accept or to pass over
     * wrongly, whatever becomes of the run-time checks. */
    bool        has_gaps;
} Iron_BorrowRuleEligibility;

const Iron_BorrowRuleEligibility *iron_borrow_rule_eligibility(Iron_BorrowRule rule);

/* What every rule needs besides closing its own gaps. */
extern const char *const IRON_BORROW_ELIGIBILITY_NEEDS;

/* The checks the pass can drop, each with the rules it stands for. A check
 * is dropped only when all of them are eligible. */
typedef enum {
    IRON_ELIDE_CHECK_POINTER = 0, /* a dereference through a checked pointer: B1 B2 B4 */
    IRON_ELIDE_CHECK_HEAP,        /* a field of a heap handle: B1 B2 */
    IRON_ELIDE_CHECK_ARENA,       /* a field of an arena handle: B1 */
    IRON_ELIDE_CHECK_LOOP_PIN,    /* the pin of a list a `for` loop iterates: B3 */
    IRON_ELIDE_CHECK_RECEIVER_PIN,/* a receiver's generation pinned for a call that may free: B1 B2 */
    IRON_ELIDE_CHECK_IFACE_PIN,   /* an interface value pinned while its method runs: B3 */
    IRON_ELIDE_CHECK_COUNT
} Iron_ElideCheck;

const char *iron_elide_check_name(Iron_ElideCheck check);
/* Bit r: the check stands for rule r. */
unsigned iron_elide_check_rules(Iron_ElideCheck check);
/* "B1 B4" */
const char *iron_elide_check_rules_text(Iron_ElideCheck check);
/* Every rule of the check is eligible, or the measurement switch below
 * says to take them as eligible. */
bool iron_elide_check_eligible(Iron_ElideCheck check);
/* Any check eligible at all. */
bool iron_elide_any_check_eligible(void);

/* Measurement only (#1133, "Benchmarks"): what elision would gain if the
 * rules were eligible. Only `ironc_elide_measure`, a compiler built for the
 * benchmarks and the differential oracle and never shipped, sets it, from
 * IRON_ELIDE_FORCE. The compiler that is installed never calls the setter,
 * so no real build can force anything.
 *   RULES: take every rule as eligible; the function conditions still apply.
 *   ALL:   also ignore the function conditions: every check the pass knows
 *          is dropped in every function with an Iron body. An upper bound,
 *          for measurement only; such a program is not checked. */
typedef enum {
    IRON_ELIDE_FORCE_NONE = 0,
    IRON_ELIDE_FORCE_RULES,
    IRON_ELIDE_FORCE_ALL
} Iron_ElideForce;

void iron_elide_set_force(Iron_ElideForce force);
Iron_ElideForce iron_elide_force(void);

/* The eligibility table, as `check --report-borrow` prints it after the
 * totals: one line per rule. `json` writes the value of the "elision" key
 * (an object, no trailing newline). */
void iron_borrow_elide_report_rules(FILE *out, bool json);

/* The value of the "rule_limits" key of the same report: the rules with
 * known gaps, each with what they are. */
void iron_borrow_rule_limits_json(FILE *out);

#endif /* IRON_BORROW_ELIDE_H */
