/* borrow_conditions.h — the conditions a path of a function keeps (#3339).
 *
 * A fact that arises under a condition (a borrow, a release) is a fact of
 * the paths where the condition held. A later `if` on the same condition
 * selects those paths again, or excludes them:
 *
 *     if first { free a }
 *     if not first { use(a) }      -- not after the release
 *
 * A client of the flow engine that wants to tell the two apart keeps, per
 * literal, the facts that exist only on paths where the literal holds. This
 * module says which conditions can be followed that way, and which literals
 * a branch decides. Literal 2i is "condition i held", 2i + 1 "it did not".
 * docs/dev/BORROW-CHECK.md, "Conditions of a path", has the rule. */
#ifndef IRON_BORROW_CONDITIONS_H
#define IRON_BORROW_CONDITIONS_H

#include "analyzer/borrow_flow.h"

#include <stdint.h>

/* How many conditions of a function are followed along its paths. */
#define IRON_PATH_CONDITIONS_MAX 8

typedef struct {
    const Iron_Node *cond[IRON_PATH_CONDITIONS_MAX];
    int              count;
    int              unassigned;   /* the first ones: over no `var` */
} Iron_PathConditions;

/* The conditions the `if`s of `root` test more than once and whose value
 * cannot change between two tests: literals, enum constants and plain
 * values held by a `val`, a parameter that is not `var` or a loop variable,
 * under `not`, `-`, comparisons, arithmetic, `and` and `or`, and whether
 * such a binding is null. Two ways to write one condition, or a condition
 * and its opposite (`a != b` and `a == b`, `a >= b` and `a < b` between
 * integers), are one condition. No such binding can be
 * assigned, given to a `var` parameter or written through a pointer; one
 * that is declared again (the next turn of a loop) asks a new question
 * (iron_path_conditions_declared).
 *
 * A local `var` counts too when only assignments change it: no pointer to
 * it is made, no function, closure or task gets it. A client must then
 * call the `declared` function at each assignment to a name as well. Such
 * conditions come last, so that a client short of room can give them up
 * first (`count = unassigned`). */
void iron_path_conditions_plan(Iron_PathConditions *out, Iron_Node *root,
                               const Iron_FlowBindings *table);

/* The literals that hold on the branch where `cond` came out as `truth`,
 * one bit each: what `not`, a true `and` and a false `or` are made of
 * included. */
uint32_t iron_path_conditions_decided(const Iron_PathConditions *p, const Iron_Node *cond,
                                      bool truth);

/* The literals of the conditions that name `binding`, one bit each: what
 * was known of them is to be forgotten where the binding is declared or
 * assigned. */
uint32_t iron_path_conditions_declared(const Iron_PathConditions *p, Iron_FlowBinding binding);

/* ── Facts of a path ─────────────────────────────────────────────────────── */

/* A client that keeps one bit set of facts (or two, `some` and `all`: a
 * fact is there when either has it) can keep beside them, in words of its
 * state, the facts that exist only on paths where a literal holds. */

/* How many words that takes for sets of `words` words; 0 when no condition
 * is followed. The words start as zero and are copied with the state. */
size_t iron_path_facts_words(const Iron_PathConditions *p, int words);

/* Fact `idx` arises on every path to this point. */
void iron_path_facts_made(const Iron_PathConditions *p, uint64_t *facts, int words, int idx);

/* A branch was entered on which the literals of `holds` hold: the facts
 * that exist only where an opposite one held are taken out of `some` and
 * `all` (NULL: none). */
void iron_path_facts_hold(const Iron_PathConditions *p, uint64_t *facts, int words,
                          uint32_t holds, uint64_t *some, uint64_t *all);

/* The binding is declared or assigned: a condition that names it is a new
 * question. */
void iron_path_facts_declared(const Iron_PathConditions *p, uint64_t *facts, int words,
                              Iron_FlowBinding binding);

/* Joins `src` into `dst`; called before the sets themselves are joined
 * (`some` by union, `all` by intersection). True when `dst` changed. */
bool iron_path_facts_join(const Iron_PathConditions *p, uint64_t *dst, const uint64_t *src,
                          int words, const uint64_t *d_some, const uint64_t *d_all,
                          const uint64_t *s_some, const uint64_t *s_all);

#endif /* IRON_BORROW_CONDITIONS_H */
