/* borrow_elide.c — which rules may drop run-time checks (#1133).
 *
 * The table below is the only place a rule is made eligible. Changing an
 * entry to eligible needs all of the following, recorded in the commit that
 * does it and in docs/dev/BORROW-CHECK.md ("Dropping run-time checks"):
 *
 *   1. no open gap of the rule in BORROW-CHECK.md ("Not followed", "What
 *      closing the remaining gaps would take") or in #1110;
 *   2. the reference model (#1130) agrees with the implementation on the
 *      fuzz corpus for that rule;
 *   3. the run-time oracle (#1124) shows zero disagreements for that rule
 *      over an agreed fuzzing history;
 *   4. the differential oracle (tests/oracles/elide_parity.sh) passes with
 *      the rule eligible.
 *
 * A gap reopened in a rule makes it ineligible again: set it back here in
 * the same change that records the gap. */

#include "analyzer/borrow_elide.h"

#include <string.h>

const char *const IRON_BORROW_ELIGIBILITY_NEEDS =
    "every rule also needs the reference model (#1130) to agree with the checker on the fuzz "
    "corpus and the run-time oracle (#1124) to show no disagreement over an agreed history";

static const Iron_BorrowRuleEligibility k_rules[IRON_BORROW_RULE_COUNT] = {
    { "B1", "a loan does not outlive its origin", false,
      "open gaps (#1110): a closure read from a field, a parameter or a list; a shared object "
      "with more than one handle; a captured cell kept in aggregate storage; a pointer into a "
      "shared object kept in a list; a drop value in a generic container", true },
    { "B2", "a consumed binding is dead", false,
      "open gaps (#1110): a task handle a callee ends on some paths only or at a computed "
      "index, or indexed by a general function; a lambda kept by a function value or by a "
      "function without a body", true },
    { "B3", "no structural change while borrowed", false,
      "open gaps (#1110): an interface variable replaced during one of its methods; a list "
      "reached through a mutable pointer field, an opaque constructor or a function value", true },
    { "B4", "long-lived places hold only static loans", false,
      "open gaps: field-specific results of opaque constructors and callees; origins in a list "
      "with mixed elements; a lambda that stores its own parameter in a global", true },
    { "B5", "raw memory stays in vouched functions", false,
      "no open gap; waits for the reference model (#1130) and the run-time oracle (#1124)", false },
    { "B6", "initialization", false,
      "no run-time check stands for it: E0314 is an error in every build", false },
    { "B7", "threads", false,
      "open gaps (#1110): a second holder of a shared handle in storage; a global written "
      "through a stored pointer; undeclared fields and interfaces crossing tasks. Until they "
      "close, a function that can reach a task keeps every check", true },
};

const Iron_BorrowRuleEligibility *iron_borrow_rule_eligibility(Iron_BorrowRule rule) {
    if ((int)rule < 0 || rule >= IRON_BORROW_RULE_COUNT) return NULL;
    return &k_rules[rule];
}

#define RULE_BIT(r) (1u << (unsigned)(r))

static const struct {
    const char *name;
    unsigned    rules;
    const char *rules_text;
} k_checks[IRON_ELIDE_CHECK_COUNT] = {
    /* A pointer may point into a heap value, so B2 stands behind it as
     * well as B1 (the storage ended) and B4 (kept in a long-lived place). */
    [IRON_ELIDE_CHECK_POINTER] = { "pointer",
                                   RULE_BIT(IRON_BORROW_RULE_B1) | RULE_BIT(IRON_BORROW_RULE_B2) |
                                       RULE_BIT(IRON_BORROW_RULE_B4),
                                   "B1 B2 B4" },
    [IRON_ELIDE_CHECK_HEAP] = { "heap",
                                RULE_BIT(IRON_BORROW_RULE_B1) | RULE_BIT(IRON_BORROW_RULE_B2),
                                "B1 B2" },
    [IRON_ELIDE_CHECK_ARENA] = { "arena", RULE_BIT(IRON_BORROW_RULE_B1), "B1" },
    [IRON_ELIDE_CHECK_LOOP_PIN] = { "loop-pin", RULE_BIT(IRON_BORROW_RULE_B3), "B3" },
    [IRON_ELIDE_CHECK_RECEIVER_PIN] = { "receiver-pin",
                                        RULE_BIT(IRON_BORROW_RULE_B1) |
                                            RULE_BIT(IRON_BORROW_RULE_B2),
                                        "B1 B2" },
    [IRON_ELIDE_CHECK_IFACE_PIN] = { "interface-pin", RULE_BIT(IRON_BORROW_RULE_B3), "B3" },
};

const char *iron_elide_check_name(Iron_ElideCheck check) {
    return (int)check >= 0 && check < IRON_ELIDE_CHECK_COUNT ? k_checks[check].name : "?";
}

unsigned iron_elide_check_rules(Iron_ElideCheck check) {
    return (int)check >= 0 && check < IRON_ELIDE_CHECK_COUNT ? k_checks[check].rules : 0;
}

const char *iron_elide_check_rules_text(Iron_ElideCheck check) {
    return (int)check >= 0 && check < IRON_ELIDE_CHECK_COUNT ? k_checks[check].rules_text : "";
}

/* Per thread, like the borrow configuration: the language server analyzes
 * on worker threads, and nothing there sets it. */
static _Thread_local Iron_ElideForce g_force = IRON_ELIDE_FORCE_NONE;

void iron_elide_set_force(Iron_ElideForce force) { g_force = force; }

Iron_ElideForce iron_elide_force(void) { return g_force; }

bool iron_elide_check_eligible(Iron_ElideCheck check) {
    if ((int)check < 0 || check >= IRON_ELIDE_CHECK_COUNT) return false;
    if (g_force != IRON_ELIDE_FORCE_NONE) return true;
    unsigned rules = k_checks[check].rules;
    if (rules == 0) return false;
    for (int r = 0; r < IRON_BORROW_RULE_COUNT; r++)
        if ((rules & RULE_BIT(r)) && !k_rules[r].eligible) return false;
    return true;
}

bool iron_elide_any_check_eligible(void) {
    for (int c = 0; c < IRON_ELIDE_CHECK_COUNT; c++)
        if (iron_elide_check_eligible((Iron_ElideCheck)c)) return true;
    return false;
}

static void json_string(FILE *out, const char *s) {
    fputc('"', out);
    for (; s && *s; s++) {
        if (*s == '"' || *s == '\\') fprintf(out, "\\%c", *s);
        else if ((unsigned char)*s < 0x20) fprintf(out, "\\u%04x", (unsigned char)*s);
        else fputc(*s, out);
    }
    fputc('"', out);
}

void iron_borrow_elide_report_rules(FILE *out, bool json) {
    if (!out) return;
    if (json) {
        fprintf(out, "{\"rules\": [");
        for (int r = 0; r < IRON_BORROW_RULE_COUNT; r++) {
            const Iron_BorrowRuleEligibility *e = &k_rules[r];
            fprintf(out, "%s\n    {\"rule\": ", r ? "," : "");
            json_string(out, e->id);
            fprintf(out, ", \"title\": ");
            json_string(out, e->title);
            fprintf(out, ", \"eligible\": %s", e->eligible ? "true" : "false");
            if (!e->eligible) {
                fprintf(out, ", \"blocked\": ");
                json_string(out, e->blocked);
            }
            fprintf(out, "}");
        }
        fprintf(out, "\n  ], \"checks\": [");
        for (int c = 0; c < IRON_ELIDE_CHECK_COUNT; c++) {
            fprintf(out, "%s\n    {\"check\": ", c ? "," : "");
            json_string(out, k_checks[c].name);
            fprintf(out, ", \"rules\": ");
            json_string(out, k_checks[c].rules_text);
            fprintf(out, ", \"eligible\": %s}",
                    iron_elide_check_eligible((Iron_ElideCheck)c) ? "true" : "false");
        }
        fprintf(out, "\n  ]}");
        return;
    }
    int eligible = 0;
    for (int r = 0; r < IRON_BORROW_RULE_COUNT; r++) eligible += k_rules[r].eligible;
    fprintf(out, "elision: %d of %d rules eligible to drop run-time checks (elide_checks)\n",
            eligible, (int)IRON_BORROW_RULE_COUNT);
    for (int r = 0; r < IRON_BORROW_RULE_COUNT; r++) {
        const Iron_BorrowRuleEligibility *e = &k_rules[r];
        if (e->eligible)
            fprintf(out, "  %s eligible      %s\n", e->id, e->title);
        else
            fprintf(out, "  %s not eligible  %s: %s\n", e->id, e->title, e->blocked);
    }
}

void iron_borrow_rule_limits_json(FILE *out) {
    if (!out) return;
    fputc('[', out);
    int n = 0;
    for (int r = 0; r < IRON_BORROW_RULE_COUNT; r++) {
        const Iron_BorrowRuleEligibility *e = &k_rules[r];
        if (!e->has_gaps) continue;
        fprintf(out, "%s\n    {\"rule\": ", n++ ? "," : "");
        json_string(out, e->id);
        fprintf(out, ", \"title\": ");
        json_string(out, e->title);
        fprintf(out, ", \"limit\": ");
        json_string(out, e->blocked);
        fputc('}', out);
    }
    fputs(n ? "\n  ]" : "]", out);
}
