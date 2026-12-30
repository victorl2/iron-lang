#ifndef IRON_CLI_BUILD_H
#define IRON_CLI_BUILD_H

#include <stdbool.h>
#include "diagnostics/diagnostics.h"

typedef enum {
    IRON_TARGET_NATIVE = 0,   /* Default: native clang build (current behavior). */
    IRON_TARGET_WEB    = 1,   /* --target=web: dispatch to build_web.c. */
    IRON_TARGET_CROSS  = 2    /* --target=<os>-<arch>: pinned clang + lld + runtime bundle (target.h). */
} IronBuildTarget;

struct IronCrossTarget;

typedef struct {
    bool        verbose;
    bool        debug_build;
    /* --debug: debug info that maps to the .iron source (#line), -g -O0 and
     * no LIR optimization, so a debugger stops on Iron lines. */
    bool        debug_info;
    bool        emit_c;           /* --emit-c: stop after writing .iron-build/<name>.c (no clang) */
    bool        run_after;        /* true for "iron run" */
    const char **run_args;        /* args after -- */
    int          run_arg_count;
    bool        use_raylib;       /* true when the source imports raylib */
    bool        use_tls;          /* the source imports http/websocket and this
                                   * ironc was built with OpenSSL (native builds) */
    bool        wants_tls;        /* the source imports http/websocket (bundle
                                   * builds link the bundle's OpenSSL) */
    bool        use_mysql;        /* the source imports mysql: compile
                                   * stdlib/iron_mysql.c (bundles carry it in
                                   * the TLS library) */
    bool        use_ml;           /* the source imports ml: compile
                                   * stdlib/iron_ml.c and link the ml
                                   * backend package (ml_backend.h) */
    bool        force_comptime;   /* --force-comptime flag: skip comptime cache */
    bool        dump_ir_passes;   /* --dump-ir-passes: print IR after each opt pass */
    bool        no_optimize;      /* --no-optimize: skip copy-prop/const-fold/DCE */
    bool        warn_fusion_break; /* --warn-fusion-break: emit diagnostics at fusion chain break points */
    bool        report_compression; /* --report-compression: show which fields were narrowed */
    bool        report_bounds_checks; /* --report-bounds-checks: list the bounds checks left after optimization */
    /* --elide-checks (#1133): drop the run-time checks the borrow checker
     * has proven cannot fail, in fully verified code, for the rules that are
     * eligible. Acts only in a release build (`release`) that is not a test,
     * debug, unoptimized or library build. */
    bool        elide_checks;
    bool        report_elided;    /* --report-elided: list the checks dropped */
    const char *target_cpu;      /* CPU requested for generated code. */
    const char *clang_cl_cpu_flag;
    const char *cpu_flag;        /* Validated Clang argument, set by iron_build. */
    const char *simd_mode;       /* dispatch, baseline, off (default dispatch). */
    IronBuildTarget target;   /* --target=native|web|<os>-<arch>. Default IRON_TARGET_NATIVE. */
    const struct IronCrossTarget *cross_target; /* when target == IRON_TARGET_CROSS */
    bool            release;  /* --release flag. Native: clang -O3. Web: Phase 7 consumes for -Oz -flto -sASSERTIONS=0. */
    /* --dev: the C is compiled at -O0 and everything else is as in a
     * default build, so the program does the same and compiles faster. The
     * web target and libraries are compiled so without it. */
    bool            dev;
    bool            strict_v3; /* --strict-v3: Phase 88 BREAK gate (enables E0260..E0264 rejections) */
    bool            emit_archive;  /* Phase 94 LIB-01: produce target/lib<name>.a, not exe.
                                    * Pipeline: clang -c -o <obj>.o <c_file>, then llvm-ar (or ar
                                    * fallback) rcs <output> <obj>.o, then unlink <obj>.o on success.
                                    * Mutually exclusive with target == IRON_TARGET_WEB (web archives
                                    * are out of v3.2 scope). */
    const char     *pkg_name;       /* Phase 94 LIB-02: for .iron-stub header. NULL = derive from output path. */
    const char     *pkg_version;    /* Phase 94 LIB-02: for .iron-stub header. NULL = "0.0.0". */
    /* Phase 94 LIB-03: extra link flags forwarded to clang link line
     * (-L<dir> / -l<name> passed to `ironc build`). Each entry is appended
     * verbatim to the clang argv just before the existing -lm. NULL / 0
     * when none were given. main.c collects any argv entry starting with
     * "-L" or "-l" into this array. */
    const char    **extra_link_flags;
    int             extra_link_flag_count;
    /* --test: keep the `test "name" { ... }` functions and emit a main that
     * lists them (`--iron-list`) and runs one (`--iron-test <n>`) instead
     * of the program's main. Other builds drop them after checking. */
    bool            test_mode;
    const char     *program_c;     /* the generated C, set by iron_build for
                                    * the compile step, which may cut it into
                                    * units (c_units.h) */
    bool            quiet;         /* no "Built: <path>" line (iron test) */
    /* --borrow-audit: the program carries the stamp table of the borrow
     * audit (cli/borrow_audit.h). Also on for test builds and under
     * IRON_BORROW_AUDIT=1; never with --release. */
    bool            borrow_audit;
    /* --build-manifest[=FILE], --check-build-manifest=FILE (build_manifest.h):
     * write the record of what the program is built from, or compare it with
     * one and build nothing. manifest_file is NULL for <output>.manifest.json. */
    bool            manifest;
    const char     *manifest_file;
    const char     *manifest_check;
    /* `iron test --allocations`: the test binary counts its allocations
     * (runtime/iron_alloc_count.h). */
    bool            count_allocations;
} IronBuildOpts;

/* How the C compiler contracts float operations in every native build: not
 * at all, so each one rounds (manual 10.6). In the build manifest too. */
#define IRON_CC_FP_CONTRACT "off"

/* Build a .iron source file to a native binary.
 * source_path: path to the .iron file
 * output_path: desired output binary path, or NULL to derive from source name
 * opts: build options
 * Returns 0 on success, non-zero on error.
 */
int iron_build(const char *source_path, const char *output_path,
               IronBuildOpts opts);

/* `--warnings-as-errors` (#2078): a build or check that reports a warning
 * in the program's own code fails. Set once by main; read by iron_build
 * and iron_check, so every build of the invocation follows it (also the
 * ones `ironc test` starts). */
void iron_warnings_as_errors_set(bool on);
bool iron_warnings_as_errors(void);

/* `--check-overflow` / `--no-check-overflow` (#3613): integer overflow stops
 * the program, or wraps. Set by main when one was given, and then follows
 * every build of the invocation, as above. Without either, a debug build
 * (`--debug`, not `--release`) checks and any other wraps. */
void iron_check_overflow_set(bool on);

/* How many warnings of `diags` stop the build: none unless the setting is
 * on; otherwise every warning outside the standard library, whose warnings
 * a program cannot fix. When some do, the line that says so is printed on
 * standard error; the caller prints the diagnostics first and fails. */
int iron_warnings_as_errors_count(const Iron_DiagList *diags);

/* ironc's lib (installed) or src (development) base directory, which
 * holds the stdlib and lib/ml; malloc'd, NULL after a diagnostic. */
char *iron_build_lib_dir(void);

#endif /* IRON_CLI_BUILD_H */
