#include "cli/check.h"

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
#include "analyzer/borrow_summary.h"
#include "parser/ast.h"
#include "cli/borrow_witness.h"
#include "analyzer/caps.h"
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

/* `--emit-witness`: one run of the program, and for each diagnostic
 * whether it confirms it (1), does not (0), or it is no borrow-check error
 * (-1). A run stops at its first failing check, so it confirms one
 * rejection at most: the first of the rule and function the audit names. */
typedef struct {
    IronWitnessRun run;
    signed char   *status;
    char          *fixture;   /* the stored trap, malloc'd, or NULL */
} Witness;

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

static bool same_chain(const IronWitnessRun *run, const Iron_Diagnostic *d, const char *fn,
                       const Iron_BorrowResult *b, const Recheck *r) {
    if (!run->stopped || !fn) return false;
    IronWitnessRun exact = *run;
    snprintf(exact.function, sizeof(exact.function), "%s", fn);
    if (!iron_witness_confirms(&exact, iron_borrow_rule_of_code(d->code), fn)) return false;
    return reaches(b, fn, run->function, 4) || reaches(b, run->function, fn, 4) ||
           drops_in(run->function, d, r);
}

static void witness_pass(const IronCheckOpts *opts, const char *source_path,
                         const Iron_DiagList *diags, const Iron_AnalyzeResult *result,
                         const Recheck *r, Witness *w) {
    memset(w, 0, sizeof(*w));
    w->status = (signed char *)calloc((size_t)(diags->count ? diags->count : 1), 1);
    bool any = false;
    for (int i = 0; i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        w->status[i] = (iron_borrow_rule_of_code(d->code) && d->level == IRON_DIAG_ERROR) ? 0 : -1;
        any |= w->status[i] == 0;
    }
    if (!any) return;
    if (r->packed)
        snprintf(w->run.why_not, sizeof(w->run.why_not),
                 "witness runs are made for a single file, not a package");
    else
        iron_witness_run(source_path, r->original, r->original_len, &w->run);
    /* The rejection in the function that stopped first, then one on the
     * same chain of calls. */
    int pick = -1;
    for (int pass = 0; pass < 2 && pick < 0; pass++)
        for (int i = 0; i < diags->count && pick < 0; i++) {
            if (w->status[i] != 0) continue;
            const Iron_Diagnostic *d = &diags->items[i];
            const char *fn = iron_borrow_unit_at(result->borrow, d->span);
            bool ok = pass == 0
                          ? iron_witness_confirms(&w->run, iron_borrow_rule_of_code(d->code), fn)
                          : same_chain(&w->run, d, fn, result->borrow, r);
            if (ok) pick = i;
        }
    if (pick < 0) return;
    const Iron_Diagnostic *d = &diags->items[pick];
    w->status[pick] = 1;
    if (opts->witness_dir) {
        char expected[1024];
        snprintf(expected, sizeof(expected), "error[E%04d]: %s", d->code,
                 d->message ? d->message : "");
        w->fixture = iron_witness_store(opts->witness_dir, source_path, r->original,
                                        r->original_len, expected, &w->run);
    }
}

static const char *witness_conservative(const Iron_Diagnostic *d, const Iron_BorrowResult *b) {
    (void)d; (void)b;
    return "no run of the program was seen to fail here: the rejection may be conservative. "
           "Apply one of the fixes, or mark the function //iron:noborrow and keep the run-time "
           "checks as its safety net";
}

static void witness_json(FILE *out, const Witness *w, int i, const Iron_Diagnostic *d,
                         const Iron_BorrowResult *b) {
    if (!w->status || w->status[i] < 0) return;
    fputs(", \"witness\": {\"status\": ", out);
    if (w->status[i] == 1) {
        fputs("\"confirmed\", \"panic\": ", out);
        iron_json_string(out, w->run.panic);
        fputs(", \"function\": ", out);
        iron_json_string(out, w->run.function);
        fputs(", \"rule\": ", out);
        iron_json_string(out, w->run.rule);
        fputs(", \"fixture\": ", out);
        if (w->fixture) iron_json_string(out, w->fixture);
        else fputs("null", out);
    } else {
        fputs("\"none\", \"reason\": ", out);
        iron_json_string(out, w->run.why_not[0] ? w->run.why_not
                              : w->run.stopped ? "the run stopped at a check of another rule or function"
                                               : "the run did not stop at a run-time check");
        fputs(", \"note\": ", out);
        iron_json_string(out, witness_conservative(d, b));
        /* What stopped the run instead, when something did. */
        if (w->run.stopped) {
            fputs(", \"stopped\": {\"panic\": ", out);
            iron_json_string(out, w->run.panic);
            fputs(", \"function\": ", out);
            iron_json_string(out, w->run.function);
            fputs(", \"rule\": ", out);
            iron_json_string(out, w->run.rule);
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
        if (w->status[i] < 0) continue;
        const Iron_Diagnostic *d = &diags->items[i];
        const char *file = d->span.filename ? d->span.filename : "";
        if (w->status[i] == 1) {
            fprintf(stderr, "witness: E%04d at %s:%u is confirmed: the program stops with `%s` "
                            "(a %s check in `%s`)\n",
                    d->code, file, (unsigned)d->span.line, w->run.panic, w->run.rule,
                    w->run.function);
            if (w->fixture) fprintf(stderr, "  stored as %s\n", w->fixture);
            continue;
        }
        fprintf(stderr, "witness: none for E%04d at %s:%u (%s): the rejection may be "
                        "conservative\n",
                d->code, file, (unsigned)d->span.line,
                w->run.why_not[0] ? w->run.why_not
                : w->run.stopped  ? "the run stopped at a check of another rule or function"
                                  : "the run did not stop at a run-time check");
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
        if (witness) {
            free(w.status);
            free(w.fixture);
        }
    } else {
        iron_diag_print_all(&diags, source);
    }

    /* `--report-borrow`: on standard output, apart from the diagnostics. */
    if (report_borrow && result.borrow)
        iron_borrow_report(result.borrow, stdout, report_borrow == 2);
    /* `--report-caps`: the capabilities of the package's functions. */
    if (report_caps && result.caps)
        iron_caps_report(result.caps, stdout, report_caps == 2);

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

    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(source);
    free(original);
    free(base_dir);
    return exit_code;
}
