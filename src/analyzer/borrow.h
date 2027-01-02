#ifndef IRON_BORROW_H
#define IRON_BORROW_H

#include "analyzer/borrow_config.h"
#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>

/* The borrow checker (docs/plans/2026-12-05-borrow-checker-design.md).
 *
 * Every function, method, test block and global initializer is analyzed on
 * every build and gets a stamp. Enforcement (borrow_config.h) only decides
 * whether a failure is reported as an error. Runs after iron_view_check,
 * on the typed AST, so `ironc check` and the language server see it. */

typedef enum {
    IRON_BORROW_STAMP_VERIFIED = 0, /* the body passes every rule */
    IRON_BORROW_STAMP_VOUCHED,      /* Iron code under `//iron:noborrow` */
    IRON_BORROW_STAMP_UNVERIFIED,   /* Iron code, no hint, fails a rule */
    IRON_BORROW_STAMP_FOREIGN       /* no Iron body: nothing is claimed */
} Iron_BorrowStamp;

typedef enum {
    IRON_BORROW_GROUP_PACKAGE = 0,  /* the package's own code */
    IRON_BORROW_GROUP_VENDOR,       /* under vendor/ in a packed source */
    IRON_BORROW_GROUP_STDLIB,       /* the prepended standard library */
    IRON_BORROW_GROUP_LIBRARY       /* a library consumed through its `.iron-stub` */
} Iron_BorrowGroup;
#define IRON_BORROW_GROUP_COUNT 4

/* Where a conclusion about a function comes from. */
typedef enum {
    IRON_BORROW_ORIGIN_INFERRED = 0,     /* the checker analyzed the body: its stamp and summary */
    IRON_BORROW_ORIGIN_FAILED,           /* the same, and the body breaks a rule */
    IRON_BORROW_ORIGIN_INCOMPLETE,       /* the analysis did not finish: nothing is proved */
    IRON_BORROW_ORIGIN_CONTRACT,         /* what the stub of a library states */
    IRON_BORROW_ORIGIN_DECLARED,         /* taken from a declaration a person wrote */
    IRON_BORROW_ORIGIN_MISSING,          /* no summary: the default stands for one */
    IRON_BORROW_ORIGIN_COUNT
} Iron_BorrowOrigin;

/* One violation a rule found, as it was reported. */
typedef struct {
    int         code;
    Iron_Span   span;
    const char *message;
    const char *label;          /* under the caret, or NULL */
    Iron_Span   related_span;   /* line 0 when there is none */
    const char *related_label;
    const char *hint;
    /* The loan path (creation, end, use, ...) in path order, built by the
     * door from what the rule noted (iron_borrow_note_step) and from the
     * two spans above. Arena-owned. */
    const Iron_DiagStep *steps;
    int                  step_count;
    /* An error on every build, whatever the enforcement of the function,
     * unless it is vouched: the program reads freed memory and no run-time
     * check stops it (iron_borrow_violation_always). */
    bool                 always;
} Iron_BorrowViolation;

/* Steps a rule notes for the violation it reports next. */
#define IRON_BORROW_MAX_NOTED 6

typedef struct {
    const Iron_Node       *decl;
    const char            *name;      /* `f`, `T.m`, `test "n"`, `global x` */
    const char            *file;
    uint32_t               line;
    Iron_BorrowStamp       stamp;
    /* Set by borrow_reach.c. Report data only (borrow_entry.h). */
    Iron_BorrowOrigin      origin;
    Iron_BorrowEnforcement enforcement;
    Iron_BorrowGroup       group;
    /* Rule violations found in the body, whatever the enforcement. The
     * first one is kept: for a function that is not enforced it is the
     * only place it is recorded. */
    int                    violations;
    /* A rule could not finish on this function (the loop limit of the flow
     * engine, memory), or its summary or one it depends on is not complete
     * (borrow_summary.h). Nothing was proved: the function is unverified
     * unless vouched, whatever violations were or were not found, and its
     * result is never cached. Not an error by itself. */
    bool                   incomplete;
    int                    reason_code;     /* 0 when there is none */
    Iron_Span              reason_span;
    const char            *reason_message;
    /* The function's summary in the syntax of `//iron:summary` (`none` for
     * the default), and whether the declaration states it with the hint
     * (borrow_summary.h). */
    const char            *summary;
    bool                   summary_declared;
    /* Set by iron_borrow_check while it runs the rules: the violations are
     * kept here and reported once every function is done, so that a result
     * can be stored and replayed (borrow_cache.h). NULL for a caller that
     * runs a rule on its own: a violation is then reported at once. */
    struct Iron_BorrowLog *log;
    /* A declaration of a library stub. It has no body here, so no rule runs
     * on it, but `stamp` is the one the library's own build recorded in the
     * stub (borrow_stub.h) and `full` whether that build found it fully
     * verified. A stub that records nothing leaves it foreign. For a
     * function with a body, `full` is what its stub will say: verified or
     * vouched, and nothing it can reach is unverified (borrow_reach.c). */
    bool                   library;
    bool                   full;
    /* Verified, and so is every Iron function it can reach through calls,
     * or vouched (borrow_reach.c). Foreign code is outside the claim. */
    bool                   fully_verified;
    /* For a verified function that is not fully verified: the shortest
     * way to a function that is not verified, `a -> b (E0376 at f.iron:3)`.
     * NULL otherwise. */
    const char            *unverified_path;
    /* The first call of the body that nothing shows to be right, and that
     * is not known to be wrong either (iron_borrow_call_unproved). The
     * function stays verified and is not fully verified; `strict` reports
     * the call. NULL when there is none. */
    const char            *unproved;
    Iron_Span              unproved_span;
    /* The functions without an Iron body that this one calls itself,
     * built-in functions included, sorted by name (borrow_reach.c). */
    const char           **foreign_calls;
    int                    foreign_call_count;
    /* Steps noted by a rule for its next violation (iron_borrow_note_step);
     * the door takes them and clears the list. */
    Iron_DiagStep          noted[IRON_BORROW_MAX_NOTED];
    int                    noted_count;
    /* The result was replayed from the stored results (borrow_cache.h),
     * not computed by the rules in this run. */
    bool                   loaded;
    /* The function conditions for dropping its run-time checks (#1133,
     * borrow_elide.h): it has an Iron body in this build, it is verified,
     * and nothing it can reach is not (vouched, unverified, a library, a
     * function without a body that handles pointers, functions, lists or
     * handles or declares a summary, a task); and no value it is given
     * (arguments, the receiver, globals) can come from code that is not.
     * Computed by borrow_reach.c on every build; whether the rules allow
     * dropping a check is decided per check. `elide_blocker` says why not,
     * NULL when it is elidable. Neither is cached or reported by
     * `--report-borrow`. */
    bool                   elidable;
    const char            *elide_blocker;
    /* For a function vouched by `//iron:noborrow` (its own or its
     * object's): the reason the directive gives ("" for none), whether the
     * checker found anything in the body (a vouch with nothing to cover is
     * not needed), and whether the directive is on a line changed since the
     * base revision (borrow_config.h). NULL and false otherwise
     * (borrow_ratchet.c). */
    const char            *vouch_reason;
    bool                   vouch_needed;
    bool                   vouch_new;
} Iron_BorrowFunc;

typedef struct Iron_BorrowResult {
    Iron_BorrowFunc *funcs;   /* arena-owned, in declaration order */
    int              count;
    /* The summary of every function and method (borrow_summary.h). */
    struct Iron_BorrowSummaries *summaries;
    /* How many functions had their body analyzed in this run and how many
     * results came from the cache (borrow_cache.h); `cached` is false when
     * the run used no cache, and `loaded` is then 0. */
    int              analyzed;
    int              loaded;
    bool             cached;
    /* The foreign boundary: how many distinct functions without an Iron
     * body the package's own code can reach, runtime stubs of the standard
     * library and `extern` functions (borrow_reach.c). */
    int              foreign_runtime;
    int              foreign_extern;
    /* The same boundary by name, sorted: runtime stubs, built-in functions
     * (`println`), which have no declaration and count as runtime, and
     * `extern` functions. */
    struct Iron_BorrowForeign *foreign;
    int              foreign_count;
    /* How many of them are taken on trust beyond their code: they take a
     * pointer, a view or a function, or return one, and declare no
     * `//iron:summary`, so the default summary stands for them. */
    int              foreign_assumed;
    /* What one entry point reaches (borrow_entry.h): only when a report
     * asked for it and the program has the function, else NULL. */
    struct Iron_BorrowEntry *entry;
    /* The globals that hold a function, themselves or inside their value,
     * as borrow_reach.c finds them: what the stub of a library states. */
    struct Iron_BorrowHeld *held;
    int              held_count;
} Iron_BorrowResult;

/* A global that holds a function. `full`: every function it may hold is
 * verified and reaches only such functions. */
typedef struct Iron_BorrowHeld {
    const Iron_Node *decl;    /* Iron_ValDecl or Iron_VarDecl */
    Iron_BorrowStamp stamp;   /* of its initializer */
    bool             full;
} Iron_BorrowHeld;

/* One function without an Iron body that the package's code can reach. */
typedef struct Iron_BorrowForeign {
    const char *name;
    bool        is_extern;
    bool        assumed;    /* handles a pointer, a view or a function on the default summary */
} Iron_BorrowForeign;

/* Stamps every analyzable declaration of `program`. Returns an arena-owned
 * result, never NULL. cancel_flag: NULL means never cancel. */
Iron_BorrowResult *iron_borrow_check(Iron_Program *program, Iron_Arena *arena,
                                     Iron_DiagList *diags,
                                     const _Atomic bool *cancel_flag);

/* The same, saying where results are cached: `in_memory` is the language
 * server, which keeps them in memory and reads no file. */
Iron_BorrowResult *iron_borrow_check_cached(Iron_Program *program, Iron_Arena *arena,
                                            Iron_DiagList *diags,
                                            const _Atomic bool *cancel_flag, bool in_memory);

/* No Iron body to analyze: an `extern func`, a runtime stub of the standard
 * library, a declaration read from a library's `.iron-stub`. */
bool iron_borrow_decl_is_foreign(const Iron_Node *decl);

/* A `drop` or `copy` block declared, without a body, in a library's
 * `.iron-stub`. It is no unit of the result: the stamps and capabilities
 * above its object speak for it. */
bool iron_borrow_decl_is_library_block(const Iron_Node *decl);

/* A rule found a violation in `fn`. In an enforced function it is emitted
 * as an error; in any other it is only recorded. The stamp becomes
 * unverified unless the function is vouched. */
void iron_borrow_violation(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                           int code, Iron_Span span, const char *message, const char *hint);

/* Has a rule recorded a violation with this code at this position of `fn`
 * during the check in progress? */
bool iron_borrow_violation_at(const Iron_BorrowFunc *fn, int code, Iron_Span span);
/* The same for any place inside `span`. */
bool iron_borrow_violation_within(const Iron_BorrowFunc *fn, int code, Iron_Span span);
/* How many of the violations found so far are errors of every build. */
int iron_borrow_violations_always(const Iron_BorrowFunc *fn);

/* Takes back the violations recorded at `span`, for one that is an error of
 * every build in their place. False when one of them is that already. */
bool iron_borrow_violation_yield(Iron_BorrowFunc *fn, int code, Iron_Span span);

/* The same, with a label under the caret and a second location with its
 * own label (related_span.line == 0 for none). */
void iron_borrow_violation_labeled(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                                   int code, Iron_Span span, const char *message,
                                   const char *label, Iron_Span related_span,
                                   const char *related_label, const char *hint);

/* The same for a violation that is an error on every build, with or
 * without `--borrow-check`: a program that reads freed memory where no
 * run-time check stops it (#1571). A vouched function is still the
 * author's word. */
void iron_borrow_violation_always(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                                  int code, Iron_Span span, const char *message,
                                  const char *label, Iron_Span related_span,
                                  const char *related_label, const char *hint);

/* A call of the body may be wrong, by a fact the checker does not follow: a
 * run-time check stops the program if it is. No violation: the stamp stays,
 * the function is not fully verified (Iron_BorrowFunc.unproved), and it is
 * an error, E0381, where the function is checked as `strict`. Kept and
 * replayed with the violations of the function. */
void iron_borrow_call_unproved(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                               Iron_Span span, const char *message, const char *label,
                               const char *hint);

/* Makes the violation of this code recorded at `span` during the check in
 * progress an error on every build. False when there is none. */
bool iron_borrow_violation_promote(Iron_BorrowFunc *fn, int code, Iron_Span span);

/* Notes one step of the loan path of the violation the rule reports next:
 * `role` is "creation", "origin", "end", "use" or "related" (a static
 * string), `label` is copied when the violation is recorded. The door adds
 * the violation's own span (the use, or for B3 the change that ends the
 * loan) and its related span when no noted step stands for them. */
void iron_borrow_note_step(Iron_BorrowFunc *fn, const char *role, Iron_Span span,
                           const char *label);

/* The rule a borrow-check code belongs to (`B1` for E0376, `strict` for
 * E0381, ...); NULL for a code of no rule of the checker. */
const char *iron_borrow_rule_of_code(int code);

/* ── Rules: each checks one function and reports through
 *    iron_borrow_violation. ────────────────────────────────────────────── */

/* B5: raw memory and direct `extern` calls (borrow_raw.c). */
void iron_borrow_rule_raw(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags);

/* Warning for an element read from a definitely emptied list. */
void iron_borrow_rule_empty(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                            const _Atomic bool *cancel_flag);

/* B2: use after `free` or a consuming call, double free, a task handle used after `await` or
 * `take()`, a Box unwrapped after `free()` (borrow_consume.c). */
void iron_borrow_rule_consume(Iron_BorrowFunc *fn, const struct Iron_BorrowSummaries *summaries,
                              Iron_Arena *arena, Iron_DiagList *diags,
                              const _Atomic bool *cancel_flag);

/* B1: a pointer, or a value holding one, is not used or returned after the
 * storage it borrows from is gone (borrow_loans.c, model in borrow_loans.h). */
void iron_borrow_rule_loans(Iron_BorrowFunc *fn, Iron_Program *program,
                            struct Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                            Iron_DiagList *diags, const _Atomic bool *cancel_flag);

/* B3: a list is not added to, removed from or replaced while a `for` loop
 * over it runs or a call holds a pointer to one of its elements
 * (borrow_structural.c). */
void iron_borrow_rule_structural(Iron_BorrowFunc *fn, Iron_Program *program,
                                 const struct Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                                 Iron_DiagList *diags);
/* B7: what a task captures, sends and reaches must be safe to use from
 * another thread (borrow_threads.c). */
void iron_borrow_task_calls(Iron_BorrowFunc *fn, const struct Iron_BorrowSummaries *summaries,
                            Iron_Arena *arena, Iron_DiagList *diags);
bool iron_borrow_task_arg_refused(const struct Iron_BorrowSummaries *summaries, const Iron_Node *call);
/* Adds to the summary of `decl` what the tasks it leaves running reach
 * that its caller may hold (IRON_TASK_READS and the kinds after it). True
 * when a fact is new. */
bool iron_borrow_task_objects_infer(const Iron_Node *decl, Iron_Program *program,
                                    struct Iron_BorrowSummaries *table, Iron_Arena *arena,
                                    const _Atomic bool *cancel_flag, bool tensors);
/* The spawns and parallel `for` loops of `decl` whose tasks are over when it
 * returns, and beside which it runs no code that is not in view. An stb_ds
 * array of the caller's. */
const Iron_Node **iron_borrow_joined_tasks(const Iron_Node *decl, Iron_Program *program,
                                           const struct Iron_BorrowSummaries *table, Iron_Arena *arena,
                                           const _Atomic bool *cancel_flag);
/* May the summary of `decl` leave `task(param)` out for those tasks: a
 * parameter whose value reaches others through `shared` and `weak` handles
 * only, where no other parameter can be a place in what it shares? */
bool iron_borrow_joined_param(const Iron_Node *decl, const Iron_Node *param);
void iron_borrow_rule_threads(Iron_BorrowFunc *fn, Iron_Program *program,
                              const struct Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              Iron_DiagList *diags, const _Atomic bool *cancel_flag);
/* A send B7 reports on its own: a pointer or a view put on a channel that
 * another thread can reach. */
bool iron_borrow_send_crosses_threads(Iron_BorrowFunc *fn, Iron_Program *program,
                                      const struct Iron_BorrowSummaries *summaries,
                                      const Iron_Node *call);

/* Facts a rule reads outside the function it checks; the result cache keys
 * on them (borrow_cache.c). */
/* B7: does `decl` do nothing with its `shared T` parameter `param` but read
 * through it (borrow_threads.c)? */
bool iron_borrow_param_only_read(const struct Iron_BorrowSummaries *table, const Iron_Node *decl,
                                 const Iron_Node *param);
/* Is `d`, the target of the call, the body it runs, whatever runs it? A
 * method called through an interface may be that of any implementation. */
bool iron_borrow_runs_that_body(const Iron_Node *call, const Iron_Node *d);
/* The same for an object that is written through an interface or a function
 * value it holds: does the function read only its other fields (#4169)? */
bool iron_borrow_param_plainly_read(const struct Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Iron_Node *param);
/* B3. A hash of the loops `decl` is running while it calls the function
 * given for params[index], itself or through what it hands it to: over its
 * parameters, under its receiver and over globals (borrow_structural.c).
 * For the signature of an interface method, those of its implementations. */
uint64_t iron_borrow_param_loops_hash(const struct Iron_BorrowSummaries *table,
                                      const Iron_Node *decl, int index);
/* B3 reads the bodies of the functions a call can reach for the lists they
 * change. Starts the table of what was read for one check of a program;
 * call it before the keys are built and before the rule runs. */
/* What a view-typed expression is a view of (view_origin in
 * borrow_structural.c): an expression that is not a view, a parameter of
 * a view type, or NULL when the source is not followed. */
const Iron_Node *iron_borrow_view_origin(const Iron_Node *e);
/* The same, with `s.bytes()`, `sb.bytes()` and `xs.spare(n)` followed to
 * the String, the builder or the list. */
const Iron_Node *iron_borrow_view_source(const Iron_Node *e);
/* A site of `decl` read once for each view a name in it may be, and the
 * view a name stands for in such a reading (borrow_structural.c, #2427). */
void iron_borrow_read_site(const Iron_Node *decl, void (*run)(void *ctx, Iron_Node *n), void *ctx,
                           Iron_Node *n);
/* Did the structural rule report what `call` changes at another place, in a
 * lambda that the call runs and no name shows (#2582)? */
bool iron_borrow_told_elsewhere(const Iron_Node *call);
const Iron_Node *iron_borrow_view_origin_read(const Iron_Node *e);
/* In such a reading: the name of a view parameter of a lambda stands for a
 * view a callee gives it, a view of the place `root` and `steps[0..*depth)`
 * (a field; NULL: an element), or somewhere under it (`*cut`: the path is
 * longer than `max`). False for any other name (#2734). */
bool iron_borrow_view_given_read(const Iron_Node *name, const struct Iron_Symbol **root,
                                 const char **steps, int max, int *depth, bool *cut);
void iron_borrow_structural_begin(const struct Iron_BorrowSummaries *summaries);
/* Frees that table and the method index the rule built, once the rules of
 * a check have run: nothing of one check is held until the thread's next. */
void iron_borrow_structural_end(void);
/* A hash of the lists `decl` (a function or a method) may change, as B3
 * sees them from a call, with the positions its reports quote. */
uint64_t iron_borrow_structural_effects_hash(const Iron_Node *decl);
/* Is `decl` a `drop` block that holds something of its receiver while a
 * global is changed? What is reported of it is read from the type of that
 * global and from what the type holds (#2566), which no key names. */
bool iron_borrow_structural_block_meets_global(const Iron_Node *decl);

/* May the callee of `call` assign the `rc` handle held in field `field` of
 * the local `root`, which the call passes by reference? Read from the
 * callee's body and the bodies of what it calls, like the effects above.
 * `cause` receives where it does, `kept` whether the callee holds the
 * handle in a `val` of its own from before it does, which keeps the object
 * alive until the call returns. */
struct Iron_Symbol;
bool iron_borrow_call_releases(const Iron_Node *call, const struct Iron_Symbol *root,
                               const char *field, Iron_Span *cause, bool *kept);
/* The global and scalar field written at entry through a local raw pointer. */
const Iron_Field *iron_borrow_stored_global_write(const Iron_Node *decl, const Iron_Ident **id);
/* B7: a hash of every write of a global by a function or a method, with its
 * position and the writer's name (borrow_threads.c). */
uint64_t iron_borrow_global_writes_hash(Iron_Program *program,
                                       const struct Iron_BorrowSummaries *summaries);

/* A global every thread may use as it is: a `Mutex`, an `RWLock`, a
 * `Channel`, an `Arena`, an atomic. `global_decl` is its declaration and
 * `name` its name: a destructuring `val (a, b) = e` declares several, and
 * each is asked about by its own type. */
bool iron_borrow_global_is_guarded(const Iron_Node *global_decl, const char *name);
/* The type of the global `name` of that declaration; NULL when not known. */
const struct Iron_Type *iron_borrow_type_of_global(const Iron_Node *global_decl, const char *name);
/* A value of the type holds nothing that leads to an object, at any depth:
 * no handle, pointer, view, closure, interface value or lock. */
bool iron_borrow_type_inert(const struct Iron_Type *t);
/* May a value of the type lead to an object of the declaration `object`
 * through a handle? True for whatever does not show what it holds. */
bool iron_borrow_type_may_hold(const struct Iron_Type *t, const void *object);
/* What interface values and closures of the program reach, as one number:
 * the result cache keys every function with a task or a send on it. */
uint64_t iron_borrow_hidden_reach_hash(Iron_Program *program, const struct Iron_BorrowSummaries *summaries);
/* Which interfaces only have values without a lock in them, as one number:
 * the turns of a parallel for are read by it (type_lock_free). */
uint64_t iron_borrow_interface_locks_hash(Iron_Program *program);
/* A global `Mutex` or `RWLock` whose contents hold a `shared` or `weak`
 * handle to an object that can be written. */
bool iron_borrow_global_holds_handle(const Iron_Node *global_decl, const char *name);
/* Does `n` take a value with a handle in it out of a guard, a channel or a
 * task (Iron_BorrowSummary.takes_held)? */
bool iron_borrow_takes_held(const Iron_Node *n);

/* What each function can reach, once every stamp is known: sets
 * fully_verified and unverified_path, counts the foreign boundary, and in a
 * function checked as `strict` reports a call that can reach a function
 * that is not verified and is not enforced itself (E0381). Run by
 * iron_borrow_check; recomputed on every build, never cached
 * (borrow_reach.c). When only diagnostics are asked for
 * (iron_analysis_set_diagnostics_only) and nothing is checked as `strict`,
 * no contract is read and there is no ratchet, no fact is set: it only
 * finds out whether a standard library body that was set aside is reached
 * (stdlib_reach.h). */
void iron_borrow_reach(Iron_Program *program, Iron_BorrowResult *result, Iron_Arena *arena,
                       Iron_DiagList *diags, const _Atomic bool *cancel_flag);

const char *iron_borrow_stamp_name(Iron_BorrowStamp stamp);
const char *iron_borrow_group_name(Iron_BorrowGroup group);
void iron_borrow_json_string(FILE *out, const char *s);

/* `--report-borrow`: one line per function of the package and of vendored
 * code, then totals per group. `json` gives every function, the standard
 * library included, in a stable order (group, file, line, name). */
void iron_borrow_report(const Iron_BorrowResult *result, FILE *out, bool json);

#endif /* IRON_BORROW_H */
