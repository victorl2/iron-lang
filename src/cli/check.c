#include "cli/check.h"
#include "cli/build.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_fix.h"
#include "analyzer/borrow_why.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/borrow_summary.h"
#include "parser/ast.h"
#include "cli/borrow_witness.h"
#include "cli/extern_header.h"
#include "analyzer/caps.h"
#include "analyzer/may.h"
#include "analyzer/stdlib_prepend.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

static char *check_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fprintf(stderr, "error: cannot seek '%s': %s\n", path, strerror(errno));
        fclose(f);
        return NULL;
    }
    long measured = ftell(f);
    if (measured < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fprintf(stderr, "error: cannot measure or rewind '%s': %s\n", path, strerror(errno));
        fclose(f);
        return NULL;
    }
    if ((uintmax_t)measured >= SIZE_MAX) {
        fprintf(stderr, "error: file '%s' is too large\n", path);
        fclose(f);
        return NULL;
    }
    size_t size = (size_t)measured;
    char *buf = malloc(size + 1);
    if (!buf) {
        fprintf(stderr, "error: out of memory reading '%s'\n", path);
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, size, f) != size) {
        fprintf(stderr, "error: cannot read complete source file '%s'\n", path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[size] = '\0';
    return buf;
}


/* ── Analyzing an edited program (borrow_fix.h) ──────────────────────────── */

typedef struct {
    const char      *source_path;
    const char      *original;      /* the source as read, before the prelude */
    size_t           original_len;
    bool             packed;        /* a package packed into one source by `iron` */
    const char      *base_dir;
    IronAnalysisMode mode;
    IronBuildTarget  target;
} Recheck;

/* The source with `file` holding `text`: the whole source for one file,
 * the file's part of a packed one. malloc'd; NULL when `file` is not in it. */
static char *source_with(const Recheck *r, const char *file, const char *text, size_t len,
                         size_t *out_len) {
    if (!r->packed) {
        char *s = (char *)malloc(len + 1);
        if (!s) return NULL;
        memcpy(s, text, len);
        s[len] = '\0';
        *out_len = len;
        return s;
    }
    return iron_packed_replace_file(r->original, r->original_len, file, text, len, out_len);
}

static bool recheck(void *ctx, const char *file, const char *text, size_t len,
                    Iron_Arena *arena, Iron_DiagList *diags, Iron_BorrowResult **borrow) {
    const Recheck *r = (const Recheck *)ctx;
    size_t n = 0;
    char *source = source_with(r, file, text, len, &n);
    if (!source) return false;
    int prepended = iron_stdlib_prepend(&source, r->source_path, r->base_dir);
    Iron_AnalyzeResult result = iron_analyze_buffer_for_target(
        source, strlen(source), r->source_path, r->mode, arena, diags, NULL, prepended + 1,
        r->target);
    *borrow = result.borrow;
    free(source);
    return result.program != NULL;
}

/* The text of the file a diagnostic is in: the source itself, or its part
 * of a packed source. */
static bool file_text(const Recheck *r, const char *file, const char **text, size_t *len) {
    if (!file) return false;
    if (!r->packed) {
        if (strcmp(file, r->source_path) != 0) return false;
        *text = r->original;
        *len = r->original_len;
        return true;
    }
    size_t start, count;
    if (!iron_packed_file_range(r->original, r->original_len, file, &start, &count)) return false;
    *text = r->original + start;
    *len = count;
    return true;
}

/* `--emit-witness`: runs of the program, and for each diagnostic whether
 * one confirms it (1), none does (0), or it is no borrow-check error (-1).
 * A run stops at its first failing check, so it confirms one rejection at
 * most. The program runs from its `main`; a rejection in another function
 * that run does not confirm is run from a test that calls the function, or
 * from a harness that calls it (borrow_witness.h). */
typedef struct {
    signed char           status;
    const IronWitnessRun *run;        /* the run that decided it, or NULL */
    char                  via[300];   /* how that run started the function */
    char                  reason[512];/* why there was no run, when none */
    char                 *fixture;    /* the stored trap, malloc'd, or NULL */
} WitnessOf;

typedef struct {
    WitnessOf       *of;              /* one per diagnostic */
    IronWitnessRun **runs;
    int              run_count, run_cap;
} Witness;

static IronWitnessRun *witness_new_run(Witness *w) {
    if (w->run_count == w->run_cap) {
        int cap = w->run_cap ? w->run_cap * 2 : 8;
        IronWitnessRun **grown = (IronWitnessRun **)realloc(w->runs, (size_t)cap * sizeof(*grown));
        if (!grown) return NULL;
        w->runs = grown;
        w->run_cap = cap;
    }
    IronWitnessRun *run = (IronWitnessRun *)calloc(1, sizeof(*run));
    if (run) w->runs[w->run_count++] = run;
    return run;
}

static void witness_free(Witness *w, int count) {
    for (int i = 0; w->of && i < count; i++) free(w->of[i].fixture);
    for (int i = 0; i < w->run_count; i++) free(w->runs[i]);
    free(w->runs);
    free(w->of);
}

/* ── Is the stop on the same chain of calls as the rejection? ─────────────
 * The check fires where the stale pointer is read, which is often not the
 * function the checker blames: a callee that reads what it was given, the
 * caller of a function that returns a pointer to its own local, the `drop`
 * block of a value destroyed after what it points to. */

static const Iron_BorrowFunc *func_named(const Iron_BorrowResult *b, const char *name) {
    for (int i = 0; b && name && i < b->count; i++)
        if (b->funcs[i].name && strcmp(b->funcs[i].name, name) == 0) return &b->funcs[i];
    return NULL;
}

static const char *label_of(const Iron_BorrowResult *b, const Iron_Node *decl) {
    for (int i = 0; b && i < b->count; i++)
        if (b->funcs[i].decl == decl) return b->funcs[i].name;
    return NULL;
}

typedef struct {
    const Iron_BorrowResult *b;
    const char             **found;   /* stb-less: a small fixed set */
    int                      count, cap;
} Callees;

static bool callee_visit(Iron_Visitor *v, Iron_Node *n) {
    Callees *c = (Callees *)v->ctx;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_Node *d = iron_borrow_callee_of(c->b->summaries, n);
    const char *name = d ? label_of(c->b, d) : NULL;
    if (name && c->count < c->cap) c->found[c->count++] = name;
    return true;
}

/* Can `from` reach `to` through calls, `depth` deep at most? */
static bool reaches(const Iron_BorrowResult *b, const char *from, const char *to, int depth) {
    if (!from || !to) return false;
    if (strcmp(from, to) == 0) return true;
    const Iron_BorrowFunc *f = func_named(b, from);
    if (!f || !f->decl || depth == 0) return false;
    const char *found[64];
    Callees c = { b, found, 0, 64 };
    Iron_Visitor v = { &c, callee_visit, NULL };
    iron_ast_walk((Iron_Node *)f->decl, &v);
    for (int i = 0; i < c.count; i++)
        if (reaches(b, found[i], to, depth - 1)) return true;
    return false;
}

/* Does `from` call `to`, at any depth? The calls the checker resolves: a
 * function passed as a value is not followed. */
static bool reachable(const Iron_BorrowResult *b, const char *from, const char *to) {
    if (!b || !from || !to || b->count <= 0) return false;
    if (strcmp(from, to) == 0) return true;
    const Iron_BorrowFunc *start = func_named(b, from);
    if (!start) return false;
    bool *seen = (bool *)calloc((size_t)b->count, sizeof(bool));
    int *queue = (int *)malloc((size_t)b->count * sizeof(int));
    bool hit = false;
    if (seen && queue) {
        int head = 0, tail = 0;
        queue[tail++] = (int)(start - b->funcs);
        seen[start - b->funcs] = true;
        while (head < tail && !hit) {
            const Iron_BorrowFunc *f = &b->funcs[queue[head++]];
            if (!f->decl) continue;
            const char *found[256];
            Callees c = { b, found, 0, 256 };
            Iron_Visitor v = { &c, callee_visit, NULL };
            iron_ast_walk((Iron_Node *)f->decl, &v);
            for (int i = 0; i < c.count && !hit; i++) {
                if (strcmp(found[i], to) == 0) { hit = true; break; }
                const Iron_BorrowFunc *g = func_named(b, found[i]);
                if (g && !seen[g - b->funcs]) {
                    seen[g - b->funcs] = true;
                    queue[tail++] = (int)(g - b->funcs);
                }
            }
        }
    }
    free(seen);
    free(queue);
    return hit;
}

/* `T.drop` runs for a value of type T the function holds: the type is
 * named in its body. */
static bool drops_in(const char *stopped, const Iron_Diagnostic *d, const Recheck *r) {
    const char *dot = strrchr(stopped, '.');
    if (!dot || strcmp(dot, ".drop") != 0) return false;
    char type[128];
    size_t n = (size_t)(dot - stopped);
    if (n == 0 || n >= sizeof(type)) return false;
    memcpy(type, stopped, n);
    type[n] = '\0';
    const char *text = r->original;
    return text && d && strstr(text, type) != NULL;
}

/* The stop is a check of the rule in `fn`, in a function it calls, in a
 * `drop` block, or (`callers`: a run from the program's own `main`) in a
 * function that calls it. A test or a harness that calls `fn` is never
 * the place: what stops there is not `fn`'s failure. */
static bool same_chain(const IronWitnessRun *run, const Iron_Diagnostic *d, const char *fn,
                       const Iron_BorrowResult *b, const Recheck *r, bool callers) {
    if (!run->stopped || !fn) return false;
    IronWitnessRun exact = *run;
    snprintf(exact.function, sizeof(exact.function), "%s", fn);
    if (!iron_witness_confirms(&exact, iron_borrow_rule_of_code(d->code), fn)) return false;
    return reaches(b, fn, run->function, 4) || (callers && reaches(b, run->function, fn, 4)) ||
           drops_in(run->function, d, r);
}

/* The rejection a run confirms among the open ones: the one in the
 * function that stopped first, then one on the same chain of calls. */
static int confirmed_by(const IronWitnessRun *run, const Iron_DiagList *diags, const bool *open,
                        const Iron_AnalyzeResult *result, const Recheck *r, bool callers) {
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < diags->count; i++) {
            if (!open[i]) continue;
            const Iron_Diagnostic *d = &diags->items[i];
            const char *fn = iron_borrow_unit_at(result->borrow, d->span);
            bool ok = pass == 0
                          ? iron_witness_confirms(run, iron_borrow_rule_of_code(d->code), fn)
                          : same_chain(run, d, fn, result->borrow, r, callers);
            if (ok) return i;
        }
    return -1;
}

static void witness_confirm(const IronCheckOpts *opts, const char *source_path,
                            const Iron_DiagList *diags, const Recheck *r,
                            const IronWitnessProgram *prog, const IronWitnessRun *run,
                            Witness *w, int i, const char *via) {
    const Iron_Diagnostic *d = &diags->items[i];
    WitnessOf *of = &w->of[i];
    of->status = 1;
    of->run = run;
    if (via != of->via) snprintf(of->via, sizeof(of->via), "%s", via);
    /* A fixture is one file that runs from its `main`: not a package or
     * a test. */
    if (opts->witness_dir && !r->packed && !prog->test) {
        char expected[1024];
        snprintf(expected, sizeof(expected), "error[E%04d]: %s", d->code,
                 d->message ? d->message : "");
        size_t len = 0;
        char *runnable = iron_witness_program_text(prog, &len);
        of->fixture = iron_witness_store(opts->witness_dir, source_path, r->original,
                                         r->original_len, expected, runnable, len, run);
        free(runnable);
    }
}

typedef struct {
    const char           *test;       /* the test's name */
    const IronWitnessRun *run;
} TestRun;

static void witness_pass(const IronCheckOpts *opts, const char *source_path,
                         const Iron_DiagList *diags, const Iron_AnalyzeResult *result,
                         const Recheck *r, Witness *w) {
    memset(w, 0, sizeof(*w));
    int count = diags->count;
    w->of = (WitnessOf *)calloc((size_t)(count ? count : 1), sizeof(WitnessOf));
    bool *open = (bool *)calloc((size_t)(count ? count : 1), sizeof(bool));
    if (!w->of || !open) { free(open); return; }
    bool any = false;
    for (int i = 0; i < count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        open[i] = iron_borrow_rule_of_code(d->code) && d->level == IRON_DIAG_ERROR;
        w->of[i].status = open[i] ? 0 : -1;
        any |= open[i];
    }
    if (!any) { free(open); return; }
    const Iron_BorrowResult *b = result->borrow;
    IronWitnessProgram whole = { source_path, r->original, r->original_len, r->packed,
                                 NULL, NULL, NULL };

    /* 1. The program from its own `main`. */
    bool has_main = func_named(b, "main") != NULL;
    const IronWitnessRun *main_run = NULL;
    if (has_main) {
        IronWitnessRun *run = witness_new_run(w);
        if (run) {
            iron_witness_run(&whole, run);
            main_run = run;
            int pick = confirmed_by(run, diags, open, result, r, true);
            if (pick >= 0) {
                witness_confirm(opts, source_path, diags, r, &whole, run, w, pick, "main");
                open[pick] = false;
            }
        }
    }

    /* 2. The rejections the run from `main` did not confirm, in another
     * function than `main`: a test that calls the function, then a harness
     * that calls it. */
    TestRun *tests = NULL;
    int test_count = 0;
    for (int i = 0; i < count; i++) {
        if (!open[i]) continue;
        WitnessOf *of = &w->of[i];
        const Iron_Diagnostic *d = &diags->items[i];
        const char *fn = iron_borrow_unit_at(b, d->span);
        /* `main` itself ran. */
        bool from_main = main_run && fn && reachable(b, "main", fn);
        if (from_main && strcmp(fn, "main") == 0) {
            of->run = main_run;
            snprintf(of->via, sizeof(of->via), "main");
            continue;
        }
        const IronWitnessRun *last = NULL;
        /* Each test that calls it, until one stops there. */
        for (int t = 0; fn && b && t < b->count && of->status != 1; t++) {
            const Iron_BorrowFunc *f = &b->funcs[t];
            if (!f->decl || f->decl->kind != IRON_NODE_FUNC_DECL ||
                !((const Iron_FuncDecl *)f->decl)->is_test || !reachable(b, f->name, fn))
                continue;
            const char *name = ((const Iron_FuncDecl *)f->decl)->test_name;
            const IronWitnessRun *run = NULL;
            for (int k = 0; k < test_count; k++)
                if (strcmp(tests[k].test, name) == 0) run = tests[k].run;
            IronWitnessProgram prog = whole;
            prog.test = name;
            if (!run) {
                IronWitnessRun *fresh = witness_new_run(w);
                TestRun *grown = (TestRun *)realloc(tests, (size_t)(test_count + 1) * sizeof(*tests));
                if (!fresh || !grown) break;
                tests = grown;
                iron_witness_run(&prog, fresh);
                tests[test_count++] = (TestRun){ name, fresh };
                run = fresh;
            }
            last = run;
            snprintf(of->via, sizeof(of->via), "test \"%s\"", name);
            bool used = false;
            for (int k = 0; k < count && !used; k++) used = w->of[k].status == 1 && w->of[k].run == run;
            if (!used && same_chain(run, d, fn, b, r, false)) {
                witness_confirm(opts, source_path, diags, r, &prog, run, w, i, of->via);
                open[i] = false;
            }
        }
        if (of->status == 1) continue;
        /* A harness. */
        char why[256] = "";
        const Iron_BorrowFunc *f = func_named(b, fn);
        char *harness = f ? iron_witness_harness(result->program, f->decl, why, sizeof(why))
                          : NULL;
        if (harness) {
            IronWitnessRun *run = witness_new_run(w);
            IronWitnessProgram prog = whole;
            prog.harness = harness;
            prog.harness_file = r->packed ? d->span.filename : NULL;
            if (run) {
                iron_witness_run(&prog, run);
                last = run;
                snprintf(of->via, sizeof(of->via), "a harness that calls `%s`", fn);
                if (same_chain(run, d, fn, b, r, false)) {
                    witness_confirm(opts, source_path, diags, r, &prog, run, w, i, of->via);
                    open[i] = false;
                }
            }
            free(harness);
        }
        if (of->status == 1) continue;
        /* A function `main` calls answers with that run. */
        if (from_main) {
            of->run = main_run;
            snprintf(of->via, sizeof(of->via), "main");
            continue;
        }
        of->run = last;
        if (!last)
            snprintf(of->reason, sizeof(of->reason),
                     "not reachable: %s, no test calls `%s`, and no harness calls it (%s)",
                     has_main ? "`main` does not call it" : "the program has no `main`",
                     fn ? fn : "the function", why[0] ? why : "the function is not known");
    }
    free(tests);
    free(open);
}

/* Why a diagnostic has no witness. */
static void witness_reason(const WitnessOf *of, char *buf, size_t size) {
    const IronWitnessRun *run = of->run;
    if (!run) snprintf(buf, size, "%s", of->reason[0] ? of->reason : "no run was made");
    else if (run->why_not[0]) snprintf(buf, size, "%s", run->why_not);
    else if (run->stopped)
        snprintf(buf, size, "the run from %s stopped at a check of another rule or function",
                 of->via);
    else if (run->timed_out)
        snprintf(buf, size, "the run from %s was killed at its time limit before it stopped "
                            "at a run-time check", of->via);
    else if (run->exit_code < 0)
        snprintf(buf, size, "the run from %s did not stop at a run-time check (%s)", of->via,
                 run->output[0] ? run->output : "it could not start");
    else if (run->exit_code == 0)
        snprintf(buf, size, "the run from %s did not stop at a run-time check", of->via);
    else
        snprintf(buf, size, "the run from %s did not stop at a run-time check (it exited with "
                            "code %d)", of->via, run->exit_code);
}

static const char *witness_conservative(const Iron_Diagnostic *d, const Iron_BorrowResult *b) {
    (void)d; (void)b;
    return "no run of the program was seen to fail here: the rejection may be conservative. "
           "Apply one of the fixes, or mark the function //iron:noborrow and keep the run-time "
           "checks as its safety net";
}

static void witness_json(FILE *out, const Witness *w, int i, const Iron_Diagnostic *d,
                         const Iron_BorrowResult *b) {
    if (!w->of || w->of[i].status < 0) return;
    const WitnessOf *of = &w->of[i];
    const IronWitnessRun *run = of->run;
    fputs(", \"witness\": {\"status\": ", out);
    if (of->status == 1) {
        fputs("\"confirmed\", \"panic\": ", out);
        iron_json_string(out, run->panic);
        fputs(", \"function\": ", out);
        iron_json_string(out, run->function);
        fputs(", \"rule\": ", out);
        iron_json_string(out, run->rule);
        fputs(", \"via\": ", out);
        iron_json_string(out, of->via);
        fputs(", \"fixture\": ", out);
        if (of->fixture) iron_json_string(out, of->fixture);
        else fputs("null", out);
    } else {
        char reason[768];
        witness_reason(of, reason, sizeof(reason));
        fputs("\"none\", \"reason\": ", out);
        iron_json_string(out, reason);
        fputs(", \"via\": ", out);
        if (run) iron_json_string(out, of->via);
        else fputs("null", out);
        fputs(", \"note\": ", out);
        iron_json_string(out, witness_conservative(d, b));
        /* A build or run killed at its time limit says nothing about the
         * rejection: a loaded machine, not a program that does not fail. */
        if (run) fprintf(out, ", \"exit_code\": %d, \"timed_out\": %s", run->exit_code,
                         run->timed_out ? "true" : "false");
        /* What stopped the run instead, when something did. */
        if (run && run->stopped) {
            fputs(", \"stopped\": {\"panic\": ", out);
            iron_json_string(out, run->panic);
            fputs(", \"function\": ", out);
            iron_json_string(out, run->function);
            fputs(", \"rule\": ", out);
            iron_json_string(out, run->rule);
            fputc('}', out);
        }
    }
    fputc('}', out);
}

/* `--format=json`: every diagnostic, and for each borrow-check error its
 * loan path and the fixes that pass the checker. */
static void print_json(const char *source_path, const Iron_DiagList *diags,
                       const Iron_AnalyzeResult *result, const Recheck *r, const Witness *w) {
    /* What a fix is checked with must not be stored as a result of this
     * package: an edited program is not the package. */
    iron_borrow_cache_config_disable();
    Iron_Arena arena = iron_arena_create(64 * 1024);
    Iron_BorrowFixStats stats = { 0, 0, 0 };
    fputs("{\n  \"version\": 1,\n  \"file\": ", stdout);
    iron_json_string(stdout, source_path);
    fputs(",\n  \"diagnostics\": [", stdout);
    for (int i = 0; i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        Iron_BorrowFix *fixes = NULL;
        int nfix = -1;
        if (iron_borrow_rule_of_code(d->code) && d->level == IRON_DIAG_ERROR) {
            const char *text = NULL;
            size_t len = 0;
            nfix = 0;
            if (file_text(r, d->span.filename, &text, &len))
                nfix = iron_borrow_fixes(d, diags, result->program, result->borrow, text, len,
                                         recheck, (void *)r, &arena, &fixes, &stats);
        }
        fputs(i ? ",\n    " : "\n    ", stdout);
        iron_diag_json_open(stdout, d, result->borrow, fixes, nfix);
        if (w) witness_json(stdout, w, i, d, result->borrow);
        fputc('}', stdout);
    }
    fputs(diags->count ? "\n  ],\n" : "],\n", stdout);
    fprintf(stdout, "  \"errors\": %d,\n  \"warnings\": %d,\n", diags->error_count,
            diags->warning_count);
    fprintf(stdout,
            "  \"fixes\": {\"tried\": %d, \"verified\": %d, \"keeps_behaviour\": %d}\n}\n",
            stats.tried, stats.verified, stats.keeps_behaviour);
    iron_arena_free(&arena);
}

/* `--emit-witness` in text: one line for each borrow-check error after the
 * diagnostics, on standard error with them. */
static void witness_text(const Iron_DiagList *diags, const Iron_AnalyzeResult *result,
                         const Recheck *r, const Witness *w) {
    iron_borrow_cache_config_disable();
    Iron_Arena arena = iron_arena_create(64 * 1024);
    for (int i = 0; i < diags->count; i++) {
        if (!w->of || w->of[i].status < 0) continue;
        const WitnessOf *of = &w->of[i];
        const Iron_Diagnostic *d = &diags->items[i];
        const char *file = d->span.filename ? d->span.filename : "";
        if (of->status == 1) {
            fprintf(stderr, "witness: E%04d at %s:%u is confirmed: the run from %s stops with "
                            "`%s` (a %s check in `%s`)\n",
                    d->code, file, (unsigned)d->span.line, of->via, of->run->panic,
                    of->run->rule, of->run->function);
            if (of->fixture) fprintf(stderr, "  stored as %s\n", of->fixture);
            continue;
        }
        char reason[768];
        witness_reason(of, reason, sizeof(reason));
        fprintf(stderr, "witness: none for E%04d at %s:%u (%s): the rejection may be "
                        "conservative\n",
                d->code, file, (unsigned)d->span.line, reason);
        const char *text = NULL;
        size_t len = 0;
        Iron_BorrowFix *fixes = NULL;
        int n = file_text(r, d->span.filename, &text, &len)
                    ? iron_borrow_fixes(d, diags, result->program, result->borrow, text, len,
                                        recheck, (void *)r, &arena, &fixes, NULL)
                    : 0;
        for (int k = 0; k < n; k++) {
            fprintf(stderr, "  fix: %s [%s]\n", fixes[k].title,
                    fixes[k].behaviour ? fixes[k].behaviour : IRON_FIX_CHANGES_ORDER);
            if (fixes[k].order) fprintf(stderr, "    order: %s\n", fixes[k].order);
        }
        const char *fn = iron_borrow_unit_at(result->borrow, d->span);
        fprintf(stderr, "  or mark `%s` with //iron:noborrow and keep the run-time checks as "
                        "its safety net\n", fn ? fn : "the function");
    }
    iron_arena_free(&arena);
}

/* ── Check: lex + parse + analyze, no codegen ────────────────────────────── */

int iron_check(const char *source_path, bool verbose, bool strict_v3,
               const IronCheckOpts *opts, IronBuildTarget target) {
    int report_borrow = opts ? opts->report_borrow : 0;
    bool json = opts && opts->json;
    int report_caps = opts ? opts->report_caps : 0;
    int report_allocs = opts ? opts->report_allocs : 0;
    int report_panics = opts ? opts->report_panics : 0;
    /* Phase 9 D-11 (Option A): the strict_v3 flag is now threaded into
     * iron_analyze_buffer via the IronAnalysisMode enum. CLI mode keeps
     * the legacy strict-v3 grammar enforcement; CLI_LENIENT honors
     * `ironc check --lenient`. Mapping below; consumed at the
     * iron_analyze_buffer call site near the bottom of this function. */
    IronAnalysisMode analysis_mode = strict_v3 ? IRON_ANALYSIS_MODE_CLI
                                                : IRON_ANALYSIS_MODE_CLI_LENIENT;
    /* The lib/ (installed) or src/ (dev build) directory holding stdlib/ */
    char *base_dir = iron_stdlib_lib_dir();
    if (!base_dir) return 1;

    /* 1. Read source file */
    char *source = check_read_file(source_path);
    if (!source) { free(base_dir); return 1; }

    /* The source as read, for the fixes of --format=json to edit. */
    bool witness = opts && opts->witness;
    char *original = (json || witness) ? strdup(source) : NULL;

    /* The stdlib prelude, shared with the language server */
    int stdlib_prepended_lines = iron_stdlib_prepend(&source, source_path, base_dir);

    /* 2. Set up arena and diagnostics */
    Iron_Arena arena = iron_arena_create(64 * 1024);
    Iron_DiagList diags = iron_diaglist_create();

    /* 3. Analyze — single call, no bypass paths (HARD-01).
     * Phase 9 D-11: analysis_mode encodes strict_v3 via the
     * IronAnalysisMode enum (CLI for strict, CLI_LENIENT for lenient). */
    /* Only the standard library the program reaches is analyzed
     * (stdlib_reach.h), unless what is asked reports on the library
     * itself: its borrow stamps or capabilities, the derivation of a
     * summary, a run of the program. */
    bool why = opts && (opts->why_file || opts->why_summary);
    /* IRON_STDLIB_ELIDE_REPORT=1 (internal): elide under --report-borrow
     * too, so the equivalence test can compare the stamps and summaries
     * of the functions the program reaches. */
    const char *elide_report = getenv("IRON_STDLIB_ELIDE_REPORT");
    bool report_anyway = elide_report && strcmp(elide_report, "1") == 0;
    iron_stdlib_elide_request((report_anyway || (!report_borrow && !report_caps && !report_allocs &&
                                                !report_panics)) &&
                              !witness && !why);
    iron_may_request(report_allocs || report_panics);
    Iron_AnalyzeResult result = iron_analyze_buffer_for_target(
        source, strlen(source), source_path,
        analysis_mode,
        &arena, &diags,
        NULL,
        stdlib_prepended_lines + 1,
        target);

    /* 4. Print all diagnostics (the excerpts follow the prelude's file
     * markers, as the lexer did) */
    iron_diag_set_user_start_line((uint32_t)stdlib_prepended_lines + 1);
    if (opts && (opts->why_file || opts->why_summary)) {
        /* Only what was asked: the diagnostics at the line go with it. */
        Iron_Arena why_arena = iron_arena_create(64 * 1024);
        bool found;
        if (opts->why_file) {
            Iron_BorrowWhy w;
            found = iron_borrow_why(result.program, result.borrow, opts->why_file,
                                    opts->why_line, opts->why_col, &why_arena, &w);
            w.at.filename = opts->why_file;
            if (json) iron_borrow_why_json(stdout, &w, &diags);
            else iron_borrow_why_text(stdout, &w, &diags);
        } else {
            Iron_BorrowWhySummary w;
            found = iron_borrow_why_summary(result.program, result.borrow, opts->why_summary,
                                            &why_arena, &w);
            if (!found)
                fprintf(stderr, "error: no function `%s` in this program\n", opts->why_summary);
            else if (json) iron_borrow_why_summary_json(stdout, &w);
            else iron_borrow_why_summary_text(stdout, &w);
        }
        iron_arena_free(&why_arena);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(original);
        free(base_dir);
        iron_may_request(false);
        iron_stdlib_elide_request(false);
        iron_stdlib_prelude_release();
        return found ? 0 : 1;
    }
    if ((json || witness) && original) {
        Recheck r = { source_path, original, strlen(original),
                      iron_file_markers_packed_source(), base_dir, analysis_mode, target };
        Witness w;
        if (witness) witness_pass(opts, source_path, &diags, &result, &r, &w);
        if (json) {
            print_json(source_path, &diags, &result, &r, witness ? &w : NULL);
        } else {
            iron_diag_print_all(&diags, source);
            witness_text(&diags, &result, &r, &w);
        }
        if (witness) witness_free(&w, diags.count);
    } else {
        iron_diag_print_all(&diags, source);
    }

    /* `--report-borrow`: on standard output, apart from the diagnostics. */
    if (report_borrow && result.borrow)
        iron_borrow_report(result.borrow, stdout, report_borrow == 2);
    /* `--report-caps`: the capabilities of the package's functions. */
    if (report_caps && result.caps)
        iron_caps_report(result.caps, stdout, report_caps == 2);
    /* `--report-allocs`, `--report-panics` (analyzer/may.h). */
    iron_may_request(false);
    if (report_allocs && result.may)
        iron_may_report(result.may, IRON_MAY_ALLOCATE, stdout, report_allocs == 2);
    if (report_panics && result.may)
        iron_may_report(result.may, IRON_MAY_PANIC, stdout, report_panics == 2);

    /* 5. Verbose: print analysis summary */
    if (verbose) {
        fprintf(stderr, "check: %s\n", source_path);
        fprintf(stderr, "  errors:   %d\n", diags.error_count);
        fprintf(stderr, "  warnings: %d\n", diags.warning_count);
        if (result.global_scope) {
            fprintf(stderr, "  analysis: complete (global scope established)\n");
        }
    }

    int exit_code = (diags.error_count > 0 || result.has_errors) ? 1 : 0;
    /* `--extern-header`: only for a program that checks. The types of a
     * program with errors are not all known, and a header written from
     * them would assert a guess. */
    if (opts && opts->extern_header) {
        if (exit_code != 0) {
            fprintf(stderr, "error: --extern-header: %s is not written, because the program "
                            "has errors\n", opts->extern_header);
        } else {
            IronExternHeaderStats stats = { 0, 0, 0 };
            if (!iron_extern_header_write(result.program, stdlib_prepended_lines + 1, source_path,
                                          opts->extern_header, &arena, &stats)) {
                exit_code = 1;
            } else if (stats.unchecked > 0) {
                fprintf(stderr, "note: --extern-header: %d declaration%s no C form and %s "
                                "written as a comment in %s\n", stats.unchecked,
                        stats.unchecked == 1 ? " has" : "s have",
                        stats.unchecked == 1 ? "is" : "are", opts->extern_header);
            }
        }
    }
    /* --warnings-as-errors: the diagnostics above stay warnings; the status
     * and one last line say that they stop the build. */
    if (exit_code == 0 && iron_warnings_as_errors_count(&diags) > 0) exit_code = 1;
    iron_stdlib_elide_request(false);

    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(source);
    free(original);
    free(base_dir);
    iron_stdlib_prelude_release();
    return exit_code;
}
