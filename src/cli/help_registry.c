/* Phase 97 HELP-04 / HELP-05 / HELP-06: central CLI help registry.
 *
 * See src/cli/help_registry.h for the design rationale. This file holds:
 *   1. The static IRON_CLI_FLAGS table (~28 entries).
 *   2. iron_help_print_subcommand: per-subcommand help text.
 *   3. iron_help_print_all: top-level help with all flags grouped.
 *
 * Plan 97-02 will swap the inline print_usage / print_help blocks in
 * src/cli/main.c and src/project/main.c for calls into this file. Plan
 * 97-01 lands only the registry + Unity tests; the CLI dispatchers
 * still print their v3.1 inline text.
 */

#include "cli/help_registry.h"
#include "cli/version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Registry ─────────────────────────────────────────────────────────────
 *
 * Subcommand grouping convention:
 *   ""        — global flags (apply to every subcommand): --help, --version, --verbose
 *   "build"   — flags accepted by `iron build` (most build-time flags live here)
 *   "run"     — flags accepted by `iron run`. Most build-time flags are mirrored
 *               from "build" so iron run --help shows the full surface; entries
 *               unique to run live here only.
 *   "check"   — `iron check`: the borrow-check enforcement flags.
 *   "fmt"     — `iron fmt` (--check).
 *   "test"    — `iron test`: the borrow-check enforcement flags.
 *   "init"    — `iron init` (--lib).
 *   "guide"   — `iron guide` (--path).
 *
 * Adding a new flag = one new row below. Ordering inside a subcommand block
 * does not need to be alphabetic in this table; the printers sort on the
 * fly via qsort + strcmp before emitting (CONTEXT.md "Within each subcommand
 * block, flags appear alphabetically (locked).").
 */
const IronCliFlag IRON_CLI_FLAGS[] = {
    /* ── Global ─────────────────────────────────────────────────────────── */
    { "", "--help",    "-h", NULL,  "Print help and exit" },
    { "", "--version", "-v", NULL,  "Print version and exit" },
    { "", "--verbose", NULL, "off", "Verbose output (show generated C, link line, etc.)" },

    /* ── iron check, iron test ──────────────────────────────────────────── */
    { "check", "--borrow-check[=MODE]", NULL, "on",   "The borrow checker: on, strict, changed, or off to build without it" },
    { "check", "--borrow-base=REV",    NULL, "HEAD",   "The git revision `borrow_check = \"changed\"` and new vouches are measured from" },
    { "check", "--no-borrow-check",    NULL, "off",    "Do not enforce the borrow checker, whatever iron.toml says, nor its errors of every build" },
    { "check", "--no-borrow-cache",    NULL, "off",    "Analyze every function again: ignore stored borrow-check results" },
    { "check", "--no-cache",         NULL, "off",    "Do everything again: ignore the kept results of whole commands, borrow checks and C compilations" },
    { "check", "--warnings-as-errors", NULL, "off",   "Fail when the program's own code has a warning" },
    { "check", "--no-warnings-as-errors", NULL, "off", "Let warnings pass, whatever iron.toml says" },
    { "check", "--report-borrow[=json]", NULL, "off",  "List every function's borrow-check stamp, then totals and what `main` reaches on trust" },
    { "check", "--borrow-entry=<func>", NULL, "main",  "The function --report-borrow follows calls from, in place of `main`" },
    { "check", "--format=json",        NULL, "text",   "Print the diagnostics as JSON, one object per line on standard output, with the fixes the compiler knows (manual 10.7)" },
    { "check", "--why=<file>:<line>[:<col>]", NULL, NULL, "List the loans live after that line, or after the call under the column: what holds them (`h.p`), from what, and why still live" },
    { "check", "--why-summary=<func>", NULL, NULL,     "Show how a function's borrow summary is derived, down to the statement adding each fact" },
    { "check", "--emit-witness[=DIR]", NULL, "off",    "Run the program to confirm each borrow error; store confirmed ones as fixtures in DIR" },
    { "check", "--update-contracts",   NULL, "off",    "Write iron.borrow: the borrow-check contracts of the package's public functions" },
    { "check", "--report-allocs[=json]", NULL, "off",  "List what every function may allocate, with a path of calls (prototype)" },
    { "check", "--report-panics[=json]", NULL, "off",  "List what may stop every function, with a path of calls (prototype)" },
    { "check", "--report-caps[=json]", NULL, "off",    "List every function's capabilities (io, net, spawn, ...), then totals" },
    { "check", "--extern-header=FILE", NULL, NULL,    "Write a C header of the program's extern funcs: prototypes, and layout assertions for the objects they hand to C" },
    { "check", "--update-ratchet",     NULL, "off",    "Raise min_verified and min_fully_verified in iron.toml to the current counts" },
    { "test", "--borrow-check[=MODE]", NULL, "on",   "The borrow checker: on, strict, or off to build without it" },
    { "test", "--dev",                NULL, "off",    "Compile the C without optimization: the same program, built faster, running slower" },
    { "test", "--no-dev",             NULL, "off",    "Optimize the C, whatever iron.toml says" },
    { "test", "--no-borrow-check",    NULL, "off",    "Do not enforce the borrow checker, whatever iron.toml says, nor its errors of every build" },
    { "test", "--no-borrow-cache",    NULL, "off",    "Analyze every function again: ignore stored borrow-check results" },
    { "test", "--no-cache",         NULL, "off",    "Do everything again: ignore the kept results of whole commands, borrow checks and C compilations" },
    { "test", "--format=json",        NULL, "text",   "Print the diagnostics as JSON, one object per line on standard output; everything else goes to standard error" },
    { "test", "--warnings-as-errors", NULL, "off",   "Fail when the program's own code has a warning" },
    { "test", "--no-warnings-as-errors", NULL, "off", "Let warnings pass, whatever iron.toml says" },
    { "test", "--check-overflow",     NULL, "off",    "Stop a test when an integer +, -, * or negation does not fit its type" },
    { "test", "--no-check-overflow",  NULL, "off",    "Let integer arithmetic wrap, whatever iron.toml says" },
    { "test", "--elide-checks",      NULL, "off",    "Accepted for symmetry: a test build keeps every run-time check" },
    { "test", "--no-elide-checks",   NULL, "off",    "Keep every run-time check (always the case in a test build)" },
    { "test", "--fuzz=N|TIME",        NULL, "off",    "Then run the tests that take generated input on new cases: a count (5000) per test, or a time (30s, 10m, 2h) in all" },
    { "test", "--replay=TOKEN",       NULL, NULL,     "Run the one case a failed test printed the token of" },
    { "test", "--allocations[=N]",    NULL, "off",    "Report what each marked region of a test allocates (Region of `import testing`), after N warm-up passes (1)" },
    { "test", "--no-c-cache",         NULL, "off",    "Compile the runtime, stdlib and program C again: ignore the C object cache" },
    { "test", "--ml-backend=FLAVOR",  NULL, "auto",   "The ml backend: cpu, a CUDA flavor (cu132), auto, or a package directory" },
    { "test", "--offline",            NULL, "off",    "Download nothing on its own (toolchain, runtime bundles, ml backend); fail with the command to run" },

    /* ── iron build ─────────────────────────────────────────────────────── */
    { "build", "--target-cpu=CPU", NULL, NULL, "Select the CPU baseline for generated code" },
    { "build", "--simd=MODE", NULL, "dispatch", "SIMD implementation (dispatch, baseline, off)" },
    { "build", "--release",            NULL, "off",    "Optimized release build (native -O3, web -Oz -flto)" },
    { "build", "--dev",                NULL, "off",    "Compile the C without optimization: the same program, built faster, running slower" },
    { "build", "--no-dev",             NULL, "off",    "Optimize the C, whatever iron.toml says" },
    { "build", "--debug",              NULL, "off",    "Debug info on Iron lines: breakpoints and stepping in gdb, lldb, VS Code" },
    { "build", "--debug-build",        NULL, "off",    "Keep .iron-build/ directory after compile for inspection" },
    { "build", "--build-manifest[=FILE]", NULL, "off", "Write what the program was built from to <output>.manifest.json, or to FILE" },
    { "build", "--build-manifest-value=NAME=VALUE", NULL, NULL, "Add a fact the compiler cannot know (a seed, the workers) to the manifest" },
    { "build", "--check-build-manifest=FILE", NULL, NULL, "Say what differs between this build and the one FILE records; build nothing" },
    { "build", "--emit-c",             NULL, "off",    "Write .iron-build/<name>.c and stop before the C compiler" },
    { "build", "--test",               NULL, "off",    "Build the test blocks into a test binary (--iron-list, --iron-test <n>)" },
    { "build", "--no-optimize",        NULL, "off",    "Skip optimization passes (for A/B comparison)" },
    { "build", "--target",             NULL, "native", "Build target: native, web, or a cross target (linux-x86_64, linux-arm64)" },
    { "build", "--strict-v3",          NULL, "on",     "Reject legacy pre-v3 syntax (default ON)" },
    { "build", "--no-strict-v3",       NULL, "off",    "Accept legacy pre-v3 syntax (debug v2 code)" },
    { "build", "--borrow-check[=MODE]", NULL, "on",   "The borrow checker: on, strict, or off to build without it" },
    { "build", "--no-borrow-check",    NULL, "off",    "Do not enforce the borrow checker, whatever iron.toml says, nor its errors of every build" },
    { "build", "--no-borrow-cache",    NULL, "off",    "Analyze every function again: ignore stored borrow-check results" },
    { "build", "--no-cache",         NULL, "off",    "Do everything again: ignore the kept results of whole commands, borrow checks and C compilations" },
    { "build", "--borrow-audit",       NULL, "off",    "Name the function and its borrow stamp when a run-time check stops the program" },
    { "build", "--no-c-cache",         NULL, "off",    "Compile the runtime, stdlib and program C again: ignore the C object cache" },
    { "build", "--force-comptime",     NULL, "off",    "Skip comptime evaluation cache" },
    { "build", "--dump-ir-passes",     NULL, "off",    "Print IR after each optimization pass" },
    { "build", "--report-compression", NULL, "off",    "Show fields narrowed for value range compression" },
    { "build", "--report-bounds-checks", NULL, "off",   "List the bounds checks left after optimization" },
    { "build", "--format=json",        NULL, "text",   "Print the diagnostics as JSON, one object per line on standard output; everything else goes to standard error" },
    { "build", "--warnings-as-errors", NULL, "off",   "Fail when the program's own code has a warning" },
    { "build", "--no-warnings-as-errors", NULL, "off", "Let warnings pass, whatever iron.toml says" },
    { "build", "--check-overflow",     NULL, "off",    "Stop the program when an integer +, -, * or negation does not fit its type (on by default with --debug)" },
    { "build", "--no-check-overflow",  NULL, "off",    "Let integer arithmetic wrap, whatever iron.toml says, also with --debug" },
    { "build", "--elide-checks",      NULL, "off",    "Release builds: drop run-time checks the borrow checker proves cannot fail (eligible rules only)" },
    { "build", "--no-elide-checks",   NULL, "off",    "Keep every run-time check, whatever iron.toml says" },
    { "build", "--report-elided",     NULL, "off",    "List the run-time checks dropped, by function and rule" },
    { "build", "--warn-fusion-break",  NULL, "off",    "Show where fusion chains are broken by non-fusible calls" },
    { "build", "--ml-backend=FLAVOR",  NULL, "auto",   "The ml backend: cpu, a CUDA flavor (cu132), auto, or a package directory" },
    { "build", "--offline",            NULL, "off",    "Download nothing on its own (toolchain, runtime bundles, ml backend); fail with the command to run" },
    { "build", "--output",             "-o", NULL,     "Output binary path" },

    /* ── iron debug ── */
    { "debug", "--gdb",  NULL, "off", "Debug with gdb (the default except on macOS)" },
    { "debug", "--lldb", NULL, "off", "Debug with lldb (the default on macOS)" },
    { "debug", "--check", NULL, "off", "Show what debugging needs here (gdb, lldb, Python, lldb-dap) and how to install it" },

    /* ── iron dap ── */
    { "dap", "--adapter", NULL, NULL, "lldb-dap or gdb to run (default: lldb-dap, else gdb 14+)" },
    { "dap", "--check", NULL, "off", "Check the adapter can run (Python 3, lldb-dap or gdb 14+), as iron debug --check" },

    /* ── iron run (mirrors most of build's surface) ── */
    { "run", "--target-cpu=CPU", NULL, NULL, "Select the CPU baseline for generated code" },
    { "run", "--simd=MODE", NULL, "dispatch", "SIMD implementation (dispatch, baseline, off)" },
    { "run", "--release",            NULL, "off",    "Optimized release build (native -O3, web -Oz -flto)" },
    { "run", "--dev",                NULL, "off",    "Compile the C without optimization: the same program, built faster, running slower" },
    { "run", "--no-dev",             NULL, "off",    "Optimize the C, whatever iron.toml says" },
    { "run", "--debug",              NULL, "off",    "Debug info on Iron lines: breakpoints and stepping in gdb, lldb, VS Code" },
    { "run", "--debug-build",        NULL, "off",    "Keep .iron-build/ directory after compile for inspection" },
    { "run", "--no-optimize",        NULL, "off",    "Skip optimization passes (for A/B comparison)" },
    { "run", "--target",             NULL, "native", "Build target: native or web (a cross target cannot run here)" },
    { "run", "--strict-v3",          NULL, "on",     "Reject legacy pre-v3 syntax (default ON)" },
    { "run", "--no-strict-v3",       NULL, "off",    "Accept legacy pre-v3 syntax (debug v2 code)" },
    { "run", "--borrow-check[=MODE]", NULL, "on",   "The borrow checker: on, strict, or off to build without it" },
    { "run", "--no-borrow-check",    NULL, "off",    "Do not enforce the borrow checker, whatever iron.toml says, nor its errors of every build" },
    { "run", "--no-borrow-cache",    NULL, "off",    "Analyze every function again: ignore stored borrow-check results" },
    { "run", "--no-cache",         NULL, "off",    "Do everything again: ignore the kept results of whole commands, borrow checks and C compilations" },
    { "run", "--borrow-audit",       NULL, "off",    "Name the function and its borrow stamp when a run-time check stops the program" },
    { "run", "--no-c-cache",         NULL, "off",    "Compile the runtime, stdlib and program C again: ignore the C object cache" },
    { "run", "--force-comptime",     NULL, "off",    "Skip comptime evaluation cache" },
    { "run", "--dump-ir-passes",     NULL, "off",    "Print IR after each optimization pass" },
    { "run", "--report-compression", NULL, "off",    "Show fields narrowed for value range compression" },
    { "run", "--report-bounds-checks", NULL, "off",   "List the bounds checks left after optimization" },
    { "run", "--warnings-as-errors", NULL, "off",   "Fail when the program's own code has a warning" },
    { "run", "--no-warnings-as-errors", NULL, "off", "Let warnings pass, whatever iron.toml says" },
    { "run", "--check-overflow",     NULL, "off",    "Stop the program when an integer +, -, * or negation does not fit its type (on by default with --debug)" },
    { "run", "--no-check-overflow",  NULL, "off",    "Let integer arithmetic wrap, whatever iron.toml says, also with --debug" },
    { "run", "--elide-checks",      NULL, "off",    "Release builds: drop run-time checks the borrow checker proves cannot fail (eligible rules only)" },
    { "run", "--no-elide-checks",   NULL, "off",    "Keep every run-time check, whatever iron.toml says" },
    { "run", "--report-elided",     NULL, "off",    "List the run-time checks dropped, by function and rule" },
    { "run", "--warn-fusion-break",  NULL, "off",    "Show where fusion chains are broken by non-fusible calls" },
    { "run", "--ml-backend=FLAVOR",  NULL, "auto",   "The ml backend: cpu, a CUDA flavor (cu132), auto, or a package directory" },
    { "run", "--offline",            NULL, "off",    "Download nothing on its own (toolchain, runtime bundles, ml backend); fail with the command to run" },
    { "run", "--output",             "-o", NULL,     "Keep the built binary at this path (default: temp file, removed on exit)" },

    /* ── iron ml ────────────────────────────────────────────────────────── */
    { "ml", "--from-source", NULL, "off", "install: build the bridge with CMake and a C++20 compiler instead of downloading it" },
    { "ml", "--force",       NULL, "off", "install: reinstall even when the installed package fits" },

    /* ── iron fmt ───────────────────────────────────────────────────────── */
    { "fmt", "--check", NULL, "off", "Check formatting without rewriting; exit 1 if the file would change" },
    { "fmt", "--migrate-comments", NULL, "off", "Rewrite `--` and `///` comments and `@fusible` to `//` in the given files or directories (default .)" },

    /* ── iron init ──────────────────────────────────────────────────────── */
    { "init", "--lib", NULL, "off", "Scaffold a library package (type = \"lib\") instead of a binary" },

    /* ── iron guide ─────────────────────────────────────────────────────── */
    { "guide", "--path", NULL, "off", "Print the directory of the documentation, for tools that read the files" },
};

const int IRON_CLI_FLAGS_COUNT = (int)(sizeof(IRON_CLI_FLAGS) / sizeof(IRON_CLI_FLAGS[0]));

/* ── Subcommand one-line summaries (used in iron_help_print_all subcommand
 *    list and in iron_help_print_subcommand banner). Hard-coded here
 *    because subcommands are commands, not flags, and don't belong in the
 *    flag registry. ───────────────────────────────────────────────────── */
typedef struct {
    const char *name;
    const char *summary;
} IronSubSummary;

static const IronSubSummary IRON_SUB_SUMMARIES[] = {
    { "build",   "Compile the package" },
    { "run",     "Compile and execute" },
    { "check",   "Type-check without emitting code" },
    { "fmt",     "Format source files" },
    { "test",    "Run package tests" },
    { "debug",   "Build with --debug and start gdb or lldb on the program" },
    { "dap",     "Debug adapter (DAP) for editors: VS Code, Neovim, Zed" },
    { "init",    "Scaffold a new package" },
    { "guide",   "Print the documentation: iron guide [TOPIC], iron guide std [MODULE], iron guide manual [SECTION]" },
    { "explain", "Print what a diagnostic means and how to fix it: iron explain E0377" },
    { "toolchain", "Show, locate, install or check the pinned C toolchain (info, path, install, check)" },
    { "ml",      "The backend of `import ml`: status, install [cpu|cu132|auto], remove [FLAVOR]" },
};

static const int IRON_SUB_SUMMARIES_COUNT =
    (int)(sizeof(IRON_SUB_SUMMARIES) / sizeof(IRON_SUB_SUMMARIES[0]));

/* Commands of `iron` that `ironc` does not have. */
static int iron_only(const char *sub) {
    return strcmp(sub, "init") == 0 || strcmp(sub, "guide") == 0 || strcmp(sub, "explain") == 0;
}

static const char *sub_summary(const char *sub) {
    if (sub == NULL) return "";
    for (int i = 0; i < IRON_SUB_SUMMARIES_COUNT; i++) {
        if (strcmp(IRON_SUB_SUMMARIES[i].name, sub) == 0) {
            return IRON_SUB_SUMMARIES[i].summary;
        }
    }
    return "";
}

/* ── Sorting helpers ─────────────────────────────────────────────────── */

static int cmp_flag_ptr(const void *a, const void *b) {
    const IronCliFlag *fa = *(const IronCliFlag *const *)a;
    const IronCliFlag *fb = *(const IronCliFlag *const *)b;
    return strcmp(fa->flag, fb->flag);
}

/* Collect entries for `sub` into `out` (caller-provided buffer of length
 * `cap`), then sort the slice ASCII-ascending by flag name. Returns the
 * number of entries collected (always <= cap; if the registry ever grows
 * past cap entries per subcommand the excess is silently ignored, but
 * cap=64 is comfortably larger than the current ~13-entry maximum block). */
static int collect_sorted(const char *sub, const IronCliFlag **out, int cap) {
    int n = 0;
    for (int i = 0; i < IRON_CLI_FLAGS_COUNT && n < cap; i++) {
        if (strcmp(IRON_CLI_FLAGS[i].subcommand, sub) == 0) {
            out[n++] = &IRON_CLI_FLAGS[i];
        }
    }
    qsort(out, (size_t)n, sizeof(*out), cmp_flag_ptr);
    return n;
}

/* Emit one flag line at the standard 2-space indent. Format:
 *   --flag-name           description [default: val]
 *   -s                    (alias for --flag-name)
 * Default segment is omitted when default_val is NULL. */
static void emit_flag_line(const IronCliFlag *f, FILE *out) {
    if (f->default_val != NULL) {
        fprintf(out, "  %-22s %s [default: %s]\n",
                f->flag, f->description, f->default_val);
    } else {
        fprintf(out, "  %-22s %s\n", f->flag, f->description);
    }
    if (f->short_flag != NULL) {
        fprintf(out, "  %-22s (alias for %s)\n", f->short_flag, f->flag);
    }
}

/* ── iron_help_print_subcommand ──────────────────────────────────────── */

void iron_help_print_subcommand(const char *prog, const char *sub, FILE *out) {
    if (prog == NULL || prog[0] == '\0') prog = "iron";
    if (sub == NULL || sub[0] == '\0') {
        iron_help_print_all(prog, out);
        return;
    }

    const char *summary = sub_summary(sub);
    if (summary[0] != '\0') {
        fprintf(out, "%s %s, %s\n\n", prog, sub, summary);
    } else {
        fprintf(out, "%s %s\n\n", prog, sub);
    }
    fprintf(out, "Usage:\n  %s %s [flags] [args]\n\n", prog, sub);

    const IronCliFlag *sorted[64];
    int n = collect_sorted(sub, sorted, 64);

    if (n == 0) {
        fprintf(out, "Flags:\n  (no subcommand-specific flags)\n");
    } else {
        fprintf(out, "Flags:\n");
        for (int i = 0; i < n; i++) {
            emit_flag_line(sorted[i], out);
        }
    }

    fprintf(out, "\nFor more information, run iron guide projects or see "
                 "https://ironlang.dev/guide/#commands\n");
}

/* ── iron_help_print_all ─────────────────────────────────────────────── */

void iron_help_print_all(const char *prog, FILE *out) {
    if (prog == NULL || prog[0] == '\0') prog = "iron";
    fprintf(out, "%s %s, Iron compiler\n\n", prog, IRON_VERSION_STRING);
    fprintf(out, "Usage:\n  %s <subcommand> [flags] [args]\n\n", prog);

    int is_ironc = strcmp(prog, "ironc") == 0;

    fprintf(out, "Subcommands:\n");
    for (int i = 0; i < IRON_SUB_SUMMARIES_COUNT; i++) {
        if (is_ironc && iron_only(IRON_SUB_SUMMARIES[i].name)) continue;
        fprintf(out, "  %-10s %s\n",
                IRON_SUB_SUMMARIES[i].name, IRON_SUB_SUMMARIES[i].summary);
    }
    fprintf(out, "\n");

    /* Global flags */
    const IronCliFlag *sorted[64];
    int n = collect_sorted("", sorted, 64);
    fprintf(out, "Global flags:\n");
    if (n == 0) {
        fprintf(out, "  (none)\n");
    } else {
        for (int i = 0; i < n; i++) {
            emit_flag_line(sorted[i], out);
        }
    }

    /* Per-subcommand sections in fixed display order. */
    for (int s = 0; s < IRON_SUB_SUMMARIES_COUNT; s++) {
        const char *sub = IRON_SUB_SUMMARIES[s].name;
        if (is_ironc && iron_only(sub)) continue;
        n = collect_sorted(sub, sorted, 64);
        fprintf(out, "\n%s %s:\n", prog, sub);
        if (n == 0) {
            fprintf(out, "  (no subcommand-specific flags)\n");
        } else {
            for (int i = 0; i < n; i++) {
                emit_flag_line(sorted[i], out);
            }
        }
    }

    fprintf(out, "\nFor more information, run iron guide or see "
                 "https://ironlang.dev/guide/#commands\n");
}
