#include <stdio.h>
#include "version_json.h"
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/stat.h>
#include "util/os.h"
#include "runtime/iron_runtime.h"   /* IRON_SANITIZED_BUILD, IRON_THREAD_STACK_SIZE */
#if !defined(_WIN32)
#include <pthread.h>
#endif
/* On Windows util/os.h brings windows.h and process.h (_beginthreadex). */

#include "cli/build.h"
#include "analyzer/check_reuse.h"
#include "cli/build_manifest.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_config.h"
#include "analyzer/borrow_contract.h"
#include "analyzer/caps.h"
#include "analyzer/borrow_ratchet.h"
#include "cli/target.h"
#include "cli/check.h"
#include "cli/diag_report.h"
#include "cli/json_summary.h"
#include "cli/fmt.h"
#include "cli/test_runner.h"
#include "cli/cc_cache.h"
#include "cli/elide_force.h"
#include "cli/version.h"
#include "cli/help_registry.h"
#include "cli/toolchain.h"
#include "cli/ml_backend.h"
#include "comptime/comptime.h"
#include "diagnostics/diagnostics.h"
#include "cli/result_cache.h"
#include "util/io_record.h"   /* last: what is read here is recorded */

#ifndef IRON_GIT_HASH
#define IRON_GIT_HASH "unknown"
#endif
#ifndef IRON_BUILD_DATE
#define IRON_BUILD_DATE "unknown"
#endif
#ifndef IRON_BINARY_NAME
#define IRON_BINARY_NAME "ironc"
#endif

static void print_version(void) {
    printf("%s %s (%s %s)\n", IRON_BINARY_NAME, IRON_VERSION_STRING, IRON_GIT_HASH, IRON_BUILD_DATE);
    iron_toolchain_print_version(stdout);
}

/*
 * print_usage: forwards to the central help registry. Phase 97 HELP-01
 * routes both error paths (no-args, unknown-command) and the top-level
 * --help request through iron_help_print_all on stdout. The exit code at
 * the call sites stays unchanged: --help requests exit 0; usage errors
 * (no-args, unknown-command) exit 1. Both print the same help text.
 */
static void print_usage(void) {
    iron_help_print_all("ironc", stdout);
}

/*
 * argv_contains_help: scan argv[start..argc) for --help or -h.
 * Returns 1 if found anywhere, 0 otherwise. Mirrors the helper in
 * src/project/main.c — kept inline rather than refactored into a shared
 * header because a 6-line helper does not justify a header round-trip.
 */
static int argv_contains_help(int argc, char **argv, int start) {
    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            return 1;
        }
    }
    return 0;
}

static int ironc_main(int argc, char **argv);
static int ironc_command(int argc, char **argv);

/* The compiler runs on a thread with a large stack. A sanitizer build's
 * frames are far larger than a release build's, and the main thread's 8 MB
 * overflowed on nesting the parser accepts (#590); an unoptimized build
 * (Debug, coverage) overflowed it too on tests/compile_fail's deepest
 * expression. On Windows the main thread has the 1-2 MB the executable
 * reserves, which a release build overflowed on that expression as well
 * (tests/compile_fail/deep_nesting_checked.iron, 0xC00000FD). */
#if defined(IRON_SANITIZED_BUILD)
#define IRONC_STACK_SIZE IRON_THREAD_STACK_SIZE
#else
#define IRONC_STACK_SIZE ((size_t)64 * 1024 * 1024)
#endif
typedef struct { int argc; char **argv; int rc; } IroncArgs;

#if !defined(_WIN32)
static void *ironc_main_thread(void *p) {
    IroncArgs *a = (IroncArgs *)p;
    a->rc = ironc_main(a->argc, a->argv);
    return NULL;
}

int main(int argc, char **argv) {
    IroncArgs a = { argc, argv, 1 };
    pthread_attr_t attr;
    pthread_t t;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, IRONC_STACK_SIZE);
    if (pthread_create(&t, &attr, ironc_main_thread, &a) != 0) {
        pthread_attr_destroy(&attr);
        return ironc_main(argc, argv);
    }
    pthread_join(t, NULL);
    pthread_attr_destroy(&attr);
    return a.rc;
}
#else
static unsigned __stdcall ironc_main_thread(void *p) {
    IroncArgs *a = (IroncArgs *)p;
    a->rc = ironc_main(a->argc, a->argv);
    return 0;
}

int main(int argc, char **argv) {
    IroncArgs a = { argc, argv, 1 };
    /* Reserve (not commit) the stack: pages are committed as it grows. */
    uintptr_t t = _beginthreadex(NULL, (unsigned)IRONC_STACK_SIZE, ironc_main_thread, &a,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t == 0) return ironc_main(argc, argv);
    WaitForSingleObject((HANDLE)t, INFINITE);
    CloseHandle((HANDLE)t);
    return a.rc;
}
#endif

static int run_command(int argc, char **argv);

/* A command whose kept result still holds is done with that result
 * (result_cache.h); any other runs, and may keep its own. */
/* The command, and with --format=json the last line of its output, which
 * says how it ended also when it failed before it read a file. */
static int ironc_main(int argc, char **argv) {
    int rc = 0;
    if (iron_result_cache_begin(argc, argv, &rc)) return rc;
    rc = run_command(argc, argv);
    iron_result_cache_end(rc);
    return rc;
}

static int run_command(int argc, char **argv) {
    if (!iron_json_stream_asked(argc, argv)) return ironc_command(argc, argv);
    if (!iron_json_report_begin()) return 1;
    return iron_json_report_end(ironc_command(argc, argv));
}

static int ironc_command(int argc, char **argv) {
    /* The measurement build's switch (elide_force.c); nothing in ironc. */
    iron_cli_elide_force_init();
    /* IRON_NO_CACHE is --no-cache; cc_cache.c reads it itself. */
    const char *no_cache = getenv("IRON_NO_CACHE");
    if (no_cache && *no_cache && strcmp(no_cache, "0") != 0) iron_borrow_cache_config_disable();
    if (argc < 2) {
        print_usage();
        return 1;
    }

    const char *cmd = argv[1];

    /* Multi-file test mode: the test harness packs the files of a fixture
     * into one source, with a file marker comment ahead of each. Only in
     * this mode is such a comment in the user's source a marker. */
    const char *multi_file_test = getenv("IRON_MULTI_FILE_TEST");
    if (multi_file_test && strcmp(multi_file_test, "1") == 0) {
        iron_file_markers_set_test_mode(true);
    }

    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-v") == 0) {
        if (argc == 3 && strcmp(argv[2], "--json") == 0) {
            iron_print_version_json();
            return 0;
        }
        print_version();
        return 0;
    }

    /* Top-level --help / -h */
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        iron_help_print_all("ironc", stdout);
        return 0;
    }

    if (strcmp(cmd, "toolchain") == 0) {
        if (argv_contains_help(argc, argv, 2)) {
            iron_help_print_subcommand("ironc", cmd, stdout);
            return 0;
        }
        return iron_toolchain_cmd(argc - 1, argv + 1);
    }

    /* ml: the backend package of `import ml` (ml_backend.h). */
    if (strcmp(cmd, "ml") == 0) {
        if (argv_contains_help(argc, argv, 2)) {
            iron_help_print_subcommand("ironc", cmd, stdout);
            return 0;
        }
        /* Global settings first: `iron ml install --offline` makes no
         * sense, but --ml-backend selects what status shows. */
        int n = 0;
        for (int i = 0; i < argc; i++) {
            if (strncmp(argv[i], "--ml-backend=", 13) == 0) iron_ml_backend_set_choice(argv[i] + 13);
            else argv[n++] = argv[i];
        }
        char *lib = iron_build_lib_dir();
        if (!lib) return 1;
        int rc = iron_ml_cmd(lib, n - 1, argv + 1);
        free(lib);
        return rc;
    }

    /*
     * Phase 97 HELP-01 / HELP-06: pre-dispatch --help scan for ironc.
     * Mirrors the iron-side scan in src/project/main.c. Subcommands recognized
     * by ironc: build, run, check, fmt, test (no `init` — that's an
     * iron-only command). Fires BEFORE the global-flag-parsing argv loop
     * below so iron_build / iron_check / iron_fmt / iron_test handlers
     * never run for --help requests.
     */
    {
        static const char *KNOWN_SUBS[] = {
            "build", "run", "check", "fmt", "test", NULL
        };
        int is_known_sub = 0;
        for (int i = 0; KNOWN_SUBS[i]; i++) {
            if (strcmp(cmd, KNOWN_SUBS[i]) == 0) { is_known_sub = 1; break; }
        }
        if (is_known_sub && argv_contains_help(argc, argv, 2)) {
            iron_help_print_subcommand("ironc", cmd, stdout);
            return 0;
        }
    }

    /* Parse global flags */
    bool verbose = false;
    bool debug_build = false;
    bool debug_info = false;
    bool dev = false;
    bool emit_c = false;
    bool test_build = false;
    const char *test_filter = NULL;
    const char *test_fuzz = NULL, *test_replay = NULL;   /* --fuzz, --replay */
    bool test_allocations = false;                       /* --allocations[=N] */
    const char *test_warmup = NULL;
    bool in_package = false;
    bool force_comptime = false;
    bool dump_ir_passes = false;
    bool no_optimize = false;
    bool warn_fusion_break = false;
    bool report_compression = false;
    bool report_bounds_checks = false;
    bool elide_checks = false;      /* --elide-checks / --no-elide-checks, last wins */
    bool report_elided = false;
    bool strict_v3 = true;
    int report_borrow = 0;   /* --report-borrow: 1 text, 2 json */
    const char *borrow_entry = NULL;   /* --borrow-entry: the function its entry view starts at */
    bool format_json = false; /* check, build and test --format=json */
    const char *why_arg = NULL;          /* check --why <file>:<line>[:<col>] */
    const char *why_summary_arg = NULL;  /* check --why-summary <func> */
    bool emit_witness = false;          /* check --emit-witness[=DIR] */
    const char *witness_dir = NULL;
    const char *extern_header = NULL;
    bool update_contracts = false;   /* --update-contracts (borrow_contract.h) */
    int report_caps = 0;     /* --report-caps: 1 text, 2 json */
    int report_allocs = 0;   /* --report-allocs: the same */
    int report_panics = 0;   /* --report-panics: the same */
    bool update_ratchet = false;     /* --update-ratchet (borrow_ratchet.h) */
    bool manifest = false;           /* --build-manifest[=FILE] (build_manifest.h) */
    const char *manifest_file = NULL, *manifest_check = NULL;
    IronBuildTarget target = IRON_TARGET_NATIVE;
    const IronCrossTarget *cross_target = NULL;
    const char *target_cpu = NULL, *simd_mode = NULL;
    bool release = false;
    bool borrow_audit = false;
    bool emit_archive = false;
    const char *pkg_name_arg = NULL;
    const char *pkg_version_arg = NULL;
    const char *source_file = NULL;
    const char *output_file = NULL;
    const char **run_args = NULL;
    int run_arg_count = 0;
    /* Phase 94 LIB-03: collect -L<dir> / -l<name> argv entries for forwarding
     * to clang's link line. main.c stores them on
     * IronBuildOpts.extra_link_flags so build.c can append them alongside
     * the existing -lm. */
    const char *extra_link_flags_buf[32];
    int extra_link_flag_count = 0;
    bool fmt_migrate = false;

    /* fmt takes a file and --check; the build flags meant nothing to it
     * (`fmt -o x f.iron` formatted a file named -o). */
    if (strcmp(cmd, "fmt") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--migrate-comments") == 0) fmt_migrate = true;
            if (argv[i][0] == '-' && argv[i][1] != '\0' &&
                strcmp(argv[i], "--check") != 0 &&
                strcmp(argv[i], "--migrate-comments") != 0) {
                fprintf(stderr, "error: unknown flag '%s' for command 'fmt'\n", argv[i]);
                return 1;
            }
        }
    }

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--debug-build") == 0) {
            debug_build = true;
        } else if (strcmp(argv[i], "--debug") == 0) {
            /* Source-level debugging: breakpoints on .iron lines (#312). */
            debug_info = true;
        } else if (strcmp(argv[i], "--test") == 0) {
            test_build = true;
        } else if (strcmp(argv[i], "--build-manifest") == 0) {
            manifest = true;
        } else if (strncmp(argv[i], "--build-manifest=", 17) == 0 ||
                   strncmp(argv[i], "--check-build-manifest=", 23) == 0) {
            const char *file = strchr(argv[i], '=') + 1;
            if (!*file) {
                fprintf(stderr, "error: %s takes a file\n", argv[i]);
                return 1;
            }
            if (argv[i][2] == 'c') manifest_check = file;
            else { manifest = true; manifest_file = file; }
        } else if (strcmp(argv[i], "--check-build-manifest") == 0) {
            fprintf(stderr, "error: --check-build-manifest takes a file: "
                            "--check-build-manifest=FILE\n");
            return 1;
        } else if (strcmp(argv[i], "--build-manifest-value") == 0) {
            fprintf(stderr, "error: --build-manifest-value takes NAME=VALUE: "
                            "--build-manifest-value=NAME=VALUE\n");
            return 1;
        } else if (strncmp(argv[i], "--build-manifest-value=", 23) == 0) {
            if (!iron_build_manifest_add_value(argv[i] + 23)) {
                fprintf(stderr, "error: --build-manifest-value takes NAME=VALUE, each NAME once "
                                "and of letters, digits, `_`, `-` and `.`, not '%s'\n",
                        argv[i] + 23);
                return 1;
            }
        } else if (strcmp(argv[i], "--emit-c") == 0) {
            emit_c = true;
        } else if (strcmp(argv[i], "--force-comptime") == 0) {
            force_comptime = true;
        } else if (strcmp(argv[i], "--dump-ir-passes") == 0) {
            dump_ir_passes = true;
        } else if (strcmp(argv[i], "--no-optimize") == 0) {
            no_optimize = true;
        } else if (strcmp(argv[i], "--warn-fusion-break") == 0) {
            warn_fusion_break = true;
        } else if (strcmp(argv[i], "--report-compression") == 0) {
            report_compression = true;
        } else if (strcmp(argv[i], "--report-bounds-checks") == 0) {
            report_bounds_checks = true;
        } else if (strcmp(argv[i], "--elide-checks") == 0) {
            elide_checks = true;
        } else if (strcmp(argv[i], "--no-elide-checks") == 0) {
            elide_checks = false;
        } else if (strcmp(argv[i], "--report-elided") == 0) {
            report_elided = true;
        } else if (strcmp(argv[i], "--output") == 0 || strcmp(argv[i], "-o") == 0) {
            if (i + 1 < argc) {
                output_file = argv[++i];
            } else {
                fprintf(stderr, "%s: --output requires a path argument\n", IRON_BINARY_NAME);
                return 1;
            }
        } else if (strcmp(argv[i], "--target-cpu") == 0 || strcmp(argv[i], "--simd") == 0) {
            const char *option = argv[i];
            if (i + 1 == argc || argv[i + 1][0] == '-') {
                fprintf(stderr, "%s: %s requires a value\n", IRON_BINARY_NAME, option);
                return 1;
            }
            if (strcmp(option, "--simd") == 0) simd_mode = argv[++i];
            else target_cpu = argv[++i];
        } else if (strncmp(argv[i], "--target-cpu=", 13) == 0) {
            target_cpu = argv[i] + 13;
        } else if (strncmp(argv[i], "--simd=", 7) == 0) {
            simd_mode = argv[i] + 7;
        } else if (strncmp(argv[i], "--target=", 9) == 0 || strcmp(argv[i], "--target") == 0) {
            const char *val;
            if (argv[i][8] == '=') {
                val = argv[i] + 9;
            } else {
                if (i + 1 >= argc) {
                    fprintf(stderr, "error: --target requires a value (native, web, or %s)\n",
                            iron_target_names());
                    return 1;
                }
                val = argv[++i];
            }
            if (strcmp(val, "web") == 0) {
                target = IRON_TARGET_WEB;
            } else if (strcmp(val, "native") == 0 || iron_target_is_host(val)) {
                /* Naming the host is the native build. */
                target = IRON_TARGET_NATIVE;
            } else if ((cross_target = iron_target_lookup(val)) != NULL) {
                target = IRON_TARGET_CROSS;
            } else {
                fprintf(stderr, "error: unknown target '%s'. valid targets: native, web, %s\n",
                        val, iron_target_names());
                return 1;
            }
        } else if (strcmp(argv[i], "--release") == 0) {
            release = true;
        } else if (strcmp(argv[i], "--dev") == 0) {
            dev = true;
        } else if (strcmp(argv[i], "--no-dev") == 0) {
            dev = false;
        } else if (strcmp(argv[i], "--offline") == 0) {
            /* No automatic downloads (toolchain.h). */
            iron_downloads_set_offline();
        } else if (strncmp(argv[i], "--ml-backend=", 13) == 0 || strcmp(argv[i], "--ml-backend") == 0) {
            /* The ml backend flavor or package directory (ml_backend.h). */
            if (argv[i][12] == '=') {
                iron_ml_backend_set_choice(argv[i] + 13);
            } else if (i + 1 < argc) {
                iron_ml_backend_set_choice(argv[++i]);
            } else {
                fprintf(stderr, "error: --ml-backend takes cpu, a CUDA flavor such as cu132, auto, "
                                "or a package directory\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--emit-archive") == 0) {
            emit_archive = true;
        } else if (strcmp(argv[i], "--pkg-name") == 0) {
            if (i + 1 < argc) {
                pkg_name_arg = argv[++i];
            } else {
                fprintf(stderr, "%s: --pkg-name requires a value\n", IRON_BINARY_NAME);
                return 1;
            }
        } else if (strcmp(cmd, "test") == 0 && (strcmp(argv[i], "--fuzz") == 0 ||
                                                strcmp(argv[i], "--replay") == 0)) {
            if (i + 1 == argc || argv[i + 1][0] == '-') {
                fprintf(stderr, "error: %s requires a value\n", argv[i]);
                return 1;
            }
            const char **slot = argv[i][2] == 'f' ? &test_fuzz : &test_replay;
            *slot = argv[++i];
        } else if (strcmp(cmd, "test") == 0 && strncmp(argv[i], "--fuzz=", 7) == 0) {
            test_fuzz = argv[i] + 7;
        } else if (strcmp(cmd, "test") == 0 && strncmp(argv[i], "--replay=", 9) == 0) {
            test_replay = argv[i] + 9;
        } else if (strcmp(cmd, "test") == 0 && strcmp(argv[i], "--allocations") == 0) {
            test_allocations = true;
        } else if (strcmp(cmd, "test") == 0 && strncmp(argv[i], "--allocations=", 14) == 0) {
            test_allocations = true;
            test_warmup = argv[i] + 14;
        } else if (strcmp(argv[i], "--packed-source") == 0) {
            /* Internal (iron): the source is a package packed into one
             * file (target/combined.iron, target/tests.iron), whose files
             * are told apart by the file markers iron wrote between them. */
            iron_file_markers_set_packed_source(true);
        } else if (strcmp(argv[i], "--package-root") == 0) {
            /* Internal (iron): the directory the `-- @file:` paths of a
             * combined package source are relative to. */
            if (i + 1 < argc) {
                iron_comptime_set_package_root(argv[++i]);
                in_package = true;
                /* (read by the report of `iron test --allocations`) */
#ifdef _WIN32
                _putenv_s("IRON_TEST_SOURCES", argv[i]);
#else
                setenv("IRON_TEST_SOURCES", argv[i], 1);
#endif
            } else {
                fprintf(stderr, "%s: --package-root requires a value\n", IRON_BINARY_NAME);
                return 1;
            }
        } else if (strcmp(argv[i], "--pkg-version") == 0) {
            if (i + 1 < argc) {
                pkg_version_arg = argv[++i];
            } else {
                fprintf(stderr, "%s: --pkg-version requires a value\n", IRON_BINARY_NAME);
                return 1;
            }
        } else if (strcmp(argv[i], "--report-borrow") == 0) {
            report_borrow = 1;
        } else if (strncmp(argv[i], "--report-borrow=", 16) == 0) {
            if (strcmp(argv[i] + 16, "json") == 0) report_borrow = 2;
            else if (strcmp(argv[i] + 16, "text") == 0) report_borrow = 1;
            else {
                fprintf(stderr, "error: --report-borrow takes text or json, not '%s'\n",
                        argv[i] + 16);
                return 1;
            }
        } else if (strncmp(argv[i], "--borrow-entry=", 15) == 0) {
            borrow_entry = argv[i] + 15;
        } else if (strcmp(argv[i], "--borrow-entry") == 0) {
            fprintf(stderr, "error: --borrow-entry takes a function: --borrow-entry=main\n");
            return 1;
        } else if (strcmp(argv[i], "--borrow-audit") == 0) {
            borrow_audit = true;
        } else if (strcmp(argv[i], "--emit-witness") == 0) {
            emit_witness = true;
        } else if (strncmp(argv[i], "--emit-witness=", 15) == 0) {
            emit_witness = true;
            witness_dir = argv[i] + 15;
        } else if (strncmp(argv[i], "--extern-header=", 16) == 0) {
            extern_header = argv[i] + 16;
            if (!*extern_header) {
                fprintf(stderr, "error: --extern-header takes a file: --extern-header=FILE\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--extern-header") == 0) {
            fprintf(stderr, "error: --extern-header takes a file: --extern-header=FILE\n");
            return 1;
        } else if (strcmp(argv[i], "--format") == 0) {
            fprintf(stderr, "error: --format takes a value: --format=json or --format=text\n");
            return 1;
        } else if (strcmp(argv[i], "--why") == 0 || strcmp(argv[i], "--why-summary") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s takes a value\n", argv[i]);
                return 1;
            }
            if (argv[i][5] == '\0') why_arg = argv[++i];
            else why_summary_arg = argv[++i];
        } else if (strncmp(argv[i], "--why=", 6) == 0) {
            why_arg = argv[i] + 6;
        } else if (strncmp(argv[i], "--why-summary=", 14) == 0) {
            why_summary_arg = argv[i] + 14;
        } else if (strncmp(argv[i], "--format=", 9) == 0) {
            if (strcmp(argv[i] + 9, "json") == 0) format_json = true;
            else if (strcmp(argv[i] + 9, "text") == 0) format_json = false;
            else {
                fprintf(stderr, "error: --format takes text or json, not '%s'\n", argv[i] + 9);
                return 1;
            }
        } else if (strncmp(argv[i], "--report-allocs", 15) == 0 ||
                   strncmp(argv[i], "--report-panics", 15) == 0) {
            int *report = argv[i][9] == 'a' ? &report_allocs : &report_panics;
            const char *form = argv[i] + 15;
            if (strcmp(form, "=json") == 0) *report = 2;
            else if (*form == '\0' || strcmp(form, "=text") == 0) *report = 1;
            else {
                fprintf(stderr, "error: %.15s takes text or json, not '%s'\n", argv[i],
                        *form == '=' ? form + 1 : form);
                return 1;
            }
        } else if (strcmp(argv[i], "--report-caps") == 0) {
            report_caps = 1;
        } else if (strncmp(argv[i], "--report-caps=", 14) == 0) {
            if (strcmp(argv[i] + 14, "json") == 0) report_caps = 2;
            else if (strcmp(argv[i] + 14, "text") == 0) report_caps = 1;
            else {
                fprintf(stderr, "error: --report-caps takes text or json, not '%s'\n",
                        argv[i] + 14);
                return 1;
            }
        } else if (strncmp(argv[i], "--caps=", 7) == 0) {
            /* Written by `iron` from the `caps` key of iron.toml: the bound
             * of the package's own code (analyzer/caps.h). */
            if (!iron_caps_config_set_default_text(argv[i] + 7)) {
                fprintf(stderr, "error: --caps takes `none`, `all` or a list of io, net, spawn, "
                                "time, random, ffi and panic, not '%s'\n", argv[i] + 7);
                return 1;
            }
        } else if (strncmp(argv[i], "--caps-path=", 12) == 0) {
            /* Written by `iron` for vendored code and tests: <prefix>=<list>. */
            if (!iron_caps_config_add_path_arg(argv[i] + 12)) {
                fprintf(stderr, "error: --caps-path takes <prefix>=<capabilities>, not '%s'\n",
                        argv[i] + 12);
                return 1;
            }
        } else if (strncmp(argv[i], "--caps-limit=", 13) == 0) {
            /* Written by `iron` from the [vendor.NAME] tables of iron.toml:
             * vendor/<name>/=<list>. */
            if (!iron_caps_config_add_limit_arg(argv[i] + 13)) {
                fprintf(stderr, "error: --caps-limit takes vendor/<name>/=<capabilities>, not '%s'\n",
                        argv[i] + 13);
                return 1;
            }
        } else if (strcmp(argv[i], "--borrow-check") == 0) {
            iron_borrow_config_set_default(IRON_BORROW_ON);
            iron_borrow_config_set_waived(false);
            iron_borrow_config_set_changed_only(false);
        } else if (strcmp(argv[i], "--no-borrow-check") == 0) {
            iron_borrow_config_set_default(IRON_BORROW_OFF);
            iron_borrow_config_set_waived(true);
            iron_borrow_config_set_changed_only(false);
        } else if (strcmp(argv[i], "--borrow-base") == 0 ||
                   strncmp(argv[i], "--borrow-base=", 14) == 0) {
            /* `iron` reads the revision and passes the changed lines. */
            fprintf(stderr, "error: --borrow-base compares a package with a git revision: run "
                            "`iron check --borrow-base=REV` in the package\n");
            return 1;
        } else if (strcmp(argv[i], "--borrow-check=changed") == 0) {
            /* On for what changed since the base revision, whose lines
             * `--borrow-changed` gives (borrow_config.h). */
            iron_borrow_config_set_default(IRON_BORROW_ON);
            iron_borrow_config_set_waived(false);
            iron_borrow_config_set_changed_only(true);
        } else if (strncmp(argv[i], "--borrow-changed=", 17) == 0) {
            const char *why = NULL;
            if (!iron_borrow_config_load_changed(argv[i] + 17, &why)) {
                fprintf(stderr, "error: the changed lines in '%s' %s\n", argv[i] + 17, why);
                return 1;
            }
        } else if (strncmp(argv[i], "--borrow-vouch-reasons=", 23) == 0) {
            if (!iron_borrow_ratchet_config_set_reasons_arg(argv[i] + 23)) {
                fprintf(stderr, "error: --borrow-vouch-reasons takes required or issue, not '%s'\n",
                        argv[i] + 23);
                return 1;
            }
        } else if (strncmp(argv[i], "--borrow-ratchet=", 17) == 0) {
            /* Written by `iron check`: the iron.toml holding the ratchet. */
            iron_borrow_ratchet_config_set_file(argv[i] + 17);
        } else if (strcmp(argv[i], "--update-ratchet") == 0) {
            update_ratchet = true;
        } else if (strncmp(argv[i], "--borrow-check=", 15) == 0) {
            Iron_BorrowMode borrow_mode;
            if (!iron_borrow_mode_parse(argv[i] + 15, &borrow_mode)) {
                fprintf(stderr, "error: --borrow-check takes off, on or strict, not '%s'\n",
                        argv[i] + 15);
                return 1;
            }
            iron_borrow_config_set_default(borrow_mode);
            iron_borrow_config_set_waived(false);
            iron_borrow_config_set_changed_only(false);
        } else if (strncmp(argv[i], "--borrow-cache-dir=", 19) == 0) {
            /* Written by `iron`: where the package keeps borrow-check results. */
            iron_borrow_cache_config_set_dir(argv[i] + 19);
        } else if (strcmp(argv[i], "--no-borrow-cache") == 0) {
            iron_borrow_cache_config_disable();
        } else if (strncmp(argv[i], "--borrow-contract=", 18) == 0) {
            /* Written by `iron`: the package's contract file (borrow_contract.h). */
            iron_borrow_contract_config_set_own(argv[i] + 18);
        } else if (strncmp(argv[i], "--borrow-contract-path=", 23) == 0) {
            /* Written by `iron` for a vendored package: <prefix>/=<file>. */
            if (!iron_borrow_contract_config_add_path_arg(argv[i] + 23)) {
                fprintf(stderr, "error: --borrow-contract-path takes <prefix>/=<file>, not '%s'\n",
                        argv[i] + 23);
                return 1;
            }
        } else if (strcmp(argv[i], "--borrow-contract-files") == 0) {
            iron_borrow_contract_config_set_files(true);
        } else if (strcmp(argv[i], "--update-contracts") == 0) {
            update_contracts = true;
        } else if (strcmp(argv[i], "--warnings-as-errors") == 0) {
            /* The last of the two wins, so a flag replaces what `iron`
             * wrote for the manifest's warnings_as_errors. */
            iron_warnings_as_errors_set(true);
        } else if (strcmp(argv[i], "--no-warnings-as-errors") == 0) {
            iron_warnings_as_errors_set(false);
        } else if (strcmp(argv[i], "--check-overflow") == 0) {
            /* The last of the two wins, as above. */
            iron_check_overflow_set(true);
        } else if (strcmp(argv[i], "--no-check-overflow") == 0) {
            iron_check_overflow_set(false);
        } else if (strncmp(argv[i], "--result-cache-dir=", 19) == 0) {
            /* Written by `iron`: where the package keeps the results of whole
             * commands. iron_result_cache_begin has read it. */
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            /* No kept result, borrow-check result or C object is used. */
            iron_borrow_cache_config_disable();
            iron_cc_cache_disable();
        } else if (strcmp(argv[i], "--no-c-cache") == 0) {
            /* Compile the runtime, stdlib and program C every time (cc_cache.h). */
            iron_cc_cache_disable();
        } else if (strncmp(argv[i], "--borrow-check-path=", 20) == 0) {
            /* Written by `iron` for vendored code: <path prefix>=<mode>. */
            if (!iron_borrow_config_add_path_arg(argv[i] + 20)) {
                fprintf(stderr, "error: --borrow-check-path takes <prefix>=<off|on|strict>, "
                                "not '%s'\n", argv[i] + 20);
                return 1;
            }
        } else if (strcmp(argv[i], "--strict-v3") == 0) {
            strict_v3 = true;
        } else if (strcmp(argv[i], "--no-strict-v3") == 0) {
            strict_v3 = false;
        } else if ((strncmp(argv[i], "-L", 2) == 0 && argv[i][2] != '\0') ||
                   (strncmp(argv[i], "-l", 2) == 0 && argv[i][2] != '\0')) {
            /* Phase 94 LIB-03: collect -L<dir> / -l<name> for the link line.
             * Only the inline form is accepted; bare "-L" / "-l" (no value)
             * falls through to the source-file slot. */
            if (extra_link_flag_count <
                (int)(sizeof(extra_link_flags_buf) / sizeof(extra_link_flags_buf[0]))) {
                extra_link_flags_buf[extra_link_flag_count++] = argv[i];
            } else {
                fprintf(stderr,
                        "%s: too many -L/-l link flags (max %zu)\n",
                        IRON_BINARY_NAME,
                        sizeof(extra_link_flags_buf) / sizeof(extra_link_flags_buf[0]));
                return 1;
            }
        } else if (strcmp(argv[i], "--") == 0) {
            /* Everything after -- is passed to the program (iron run) */
            run_args = (const char **)&argv[i + 1];
            run_arg_count = argc - i - 1;
            break;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0' &&
                   !(strcmp(cmd, "fmt") == 0 && (strcmp(argv[i], "--check") == 0 ||
                                                strcmp(argv[i], "--migrate-comments") == 0))) {
            /* Unknown flags were taken as the source path (before it) or
             * silently ignored (after it). */
            fprintf(stderr, "error: unknown flag '%s' for command '%s'\n",
                    argv[i], cmd);
            return 1;
        } else if (strcmp(cmd, "fmt") == 0 &&
                   (strcmp(argv[i], "--check") == 0 ||
                    strcmp(argv[i], "--migrate-comments") == 0)) {
            /* fmt's own flag, read by the fmt branch below */
        } else if (strcmp(argv[i], "-") == 0) {
            fprintf(stderr, "error: %s %s does not read source from standard input; "
                            "pass a .iron file\n", IRON_BINARY_NAME, cmd);
            return 1;
        } else if (!source_file && argv[i][0] != '-') {
            source_file = argv[i];
        } else if (fmt_migrate && strcmp(cmd, "fmt") == 0 && argv[i][0] != '-') {
            /* Migration accepts multiple file and directory paths. */
        } else if (strcmp(cmd, "test") == 0 && !test_filter && argv[i][0] != '-') {
            /* `test <file> <filter>`: run the tests whose name contains it. */
            test_filter = argv[i];
        } else {
            /* A second file was ignored without a word. */
            fprintf(stderr, "error: unexpected argument '%s' for command '%s'\n", argv[i], cmd);
            if (strcmp(cmd, "run") == 0)
                fprintf(stderr, "  = help: pass arguments to the program after --: "
                                "%s run %s -- %s\n", IRON_BINARY_NAME,
                        source_file ? source_file : "file.iron", argv[i]);
            else if (strcmp(cmd, "test") != 0)
                fprintf(stderr, "  = help: %s %s takes one file\n", IRON_BINARY_NAME, cmd);
            return 1;
        }
    }

    /* `test <file> -- <filter>`: a filter that starts with '-'. */
    if (strcmp(cmd, "test") == 0 && run_arg_count > 0) {
        if (test_filter || run_arg_count > 1) {
            fprintf(stderr, "error: unexpected argument '%s' for command 'test'\n",
                    run_args[run_arg_count - 1]);
            return 1;
        }
        test_filter = run_args[0];
    }

    /* A directory where a file is expected read as an empty program. */
    if (source_file && (strcmp(cmd, "build") == 0 || strcmp(cmd, "run") == 0 ||
                        strcmp(cmd, "check") == 0 ||
                        (strcmp(cmd, "fmt") == 0 && !fmt_migrate))) {
        struct stat sst;
        if (stat(source_file, &sst) == 0 && S_ISDIR(sst.st_mode)) {
            fprintf(stderr, "error: '%s' is a directory, not a .iron file\n", source_file);
            if (strcmp(cmd, "fmt") != 0)
                fprintf(stderr, "  = help: to build a package, run `iron %s` in its directory\n", cmd);
            return 1;
        }
    }

    if (format_json && strcmp(cmd, "check") != 0 && strcmp(cmd, "build") != 0 &&
        strcmp(cmd, "test") != 0) {
        fprintf(stderr, "error: --format=json belongs to the check, build and test commands: "
                        "%s check --format=json\n", IRON_BINARY_NAME);
        return 1;
    }
    if (format_json && report_borrow) {
        fprintf(stderr, "error: --format=json and --report-borrow both write to standard "
                        "output: run them separately\n");
        return 1;
    }
    if ((manifest || manifest_check || iron_build_manifest_value_count() > 0) &&
        strcmp(cmd, "build") != 0) {
        fprintf(stderr, "error: a build manifest belongs to the build command: "
                        "%s build --build-manifest\n", IRON_BINARY_NAME);
        return 1;
    }
    if (manifest && (manifest_check || emit_c)) {
        fprintf(stderr, "error: --build-manifest describes a program that was built: it does not "
                        "go with %s\n", manifest_check ? "--check-build-manifest" : "--emit-c");
        return 1;
    }
    if (iron_build_manifest_value_count() > 0 && !manifest) {
        fprintf(stderr, "error: --build-manifest-value needs --build-manifest\n");
        return 1;
    }
    if (update_contracts) {
        if (strcmp(cmd, "check") != 0) {
            fprintf(stderr, "error: --update-contracts belongs to the check command: "
                            "iron check --update-contracts\n");
            return 1;
        }
        if (!iron_borrow_contract_config_active()) {
            fprintf(stderr, "error: --update-contracts writes a package's iron.borrow: run "
                            "`iron check --update-contracts` in the package\n");
            return 1;
        }
        iron_borrow_contract_config_set_update(true);
    }
    if (update_ratchet) {
        if (strcmp(cmd, "check") != 0 || !iron_borrow_ratchet_config_file_set()) {
            fprintf(stderr, "error: --update-ratchet raises the ratchet in a package's iron.toml: "
                            "run `iron check --update-ratchet` in the package\n");
            return 1;
        }
        iron_borrow_ratchet_config_set_update(true);
    }
    if (iron_borrow_config_changed_only() && !iron_borrow_config_changed_loaded()) {
        fprintf(stderr, "error: --borrow-check=changed needs the changed lines: run `iron check` "
                        "or `iron build` in a package kept in git\n");
        return 1;
    }
    /* The ratchet and new vouches are for `check`, what CI runs. */
    if (strcmp(cmd, "check") != 0) iron_borrow_ratchet_config_set_file(NULL);
    iron_borrow_ratchet_config_set_report_new(strcmp(cmd, "check") == 0 &&
                                              iron_borrow_config_changed_loaded());
    /* `check` is what CI runs: an out-of-date contract file fails it, and
     * only warns elsewhere. */
    iron_borrow_contract_config_set_stale_error(strcmp(cmd, "check") == 0);

    if ((why_arg || why_summary_arg) && (strcmp(cmd, "check") != 0 || report_borrow)) {
        fprintf(stderr, "error: --why and --why-summary belong to the check command, without "
                        "--report-borrow: %s check --why main.iron:12\n", IRON_BINARY_NAME);
        return 1;
    }
    if (why_arg && why_summary_arg) {
        fprintf(stderr, "error: give --why or --why-summary, not both\n");
        return 1;
    }
    if (extern_header && strcmp(cmd, "check") != 0) {
        fprintf(stderr, "error: --extern-header belongs to the check command: "
                        "%s check --extern-header=FILE main.iron\n", IRON_BINARY_NAME);
        return 1;
    }
    if (emit_witness && strcmp(cmd, "check") != 0) {
        fprintf(stderr, "error: --emit-witness belongs to the check command: "
                        "%s check --emit-witness main.iron\n", IRON_BINARY_NAME);
        return 1;
    }
    if (format_json && report_caps) {
        fprintf(stderr, "error: --format=json and --report-caps both write to standard "
                        "output: run them separately\n");
        return 1;
    }
    if (format_json && (report_allocs || report_panics)) {
        fprintf(stderr, "error: --format=json and %s both write to standard output: run them "
                        "separately\n", report_allocs ? "--report-allocs" : "--report-panics");
        return 1;
    }
    if ((report_allocs || report_panics) && strcmp(cmd, "check") != 0) {
        const char *flag = report_allocs ? "--report-allocs" : "--report-panics";
        fprintf(stderr, "error: %s belongs to the check command: %s check %s\n", flag,
                IRON_BINARY_NAME, flag);
        return 1;
    }
    if (report_caps && strcmp(cmd, "check") != 0) {
        fprintf(stderr, "error: --report-caps belongs to the check command: "
                        "%s check --report-caps\n", IRON_BINARY_NAME);
        return 1;
    }

    if (report_borrow && strcmp(cmd, "check") != 0) {
        fprintf(stderr, "error: --report-borrow belongs to the check command: "
                        "%s check --report-borrow\n", IRON_BINARY_NAME);
        return 1;
    }

    if (dev && release) {
        fprintf(stderr, "error: --dev and --release exclude each other: --dev compiles the C without "
                        "optimization\n");
        return 1;
    }

    if (borrow_entry && (!report_borrow || !borrow_entry[0])) {
        fprintf(stderr, "error: --borrow-entry names the function the entry view of "
                        "--report-borrow starts at: %s check --report-borrow "
                        "--borrow-entry=main\n", IRON_BINARY_NAME);
        return 1;
    }

    if (strcmp(cmd, "build") == 0) {
        if (!source_file) {
            fprintf(stderr, "%s build: missing source file\n", IRON_BINARY_NAME);
            return 1;
        }
        IronBuildOpts opts = {
            .verbose        = verbose,
            .debug_build    = debug_build,
            .debug_info     = debug_info,
            .emit_c         = emit_c,
            .run_after      = false,
            .run_args       = NULL,
            .run_arg_count  = 0,
            .use_raylib     = false,
            .force_comptime = force_comptime,
            .dump_ir_passes = dump_ir_passes,
            .no_optimize    = no_optimize,
            .warn_fusion_break = warn_fusion_break,
            .report_compression = report_compression,
            .report_bounds_checks = report_bounds_checks,
            .elide_checks   = elide_checks,
            .report_elided  = report_elided,
            .target         = target,
            .cross_target   = cross_target,
            .target_cpu     = target_cpu,
            .simd_mode      = simd_mode,
            .release        = release,
            .dev            = dev,
            .strict_v3      = strict_v3,
            .emit_archive   = emit_archive,
            .pkg_name       = pkg_name_arg,
            .pkg_version    = pkg_version_arg,
            .extra_link_flags = extra_link_flag_count > 0 ? extra_link_flags_buf : NULL,
            .extra_link_flag_count = extra_link_flag_count,
            .test_mode      = test_build,
            .borrow_audit   = borrow_audit,
            .manifest       = manifest,
            .manifest_file  = manifest_file,
            .manifest_check = manifest_check
        };
        return iron_build(source_file, output_file, opts);
    }

    /* `run -o <path>` keeps the built binary at <path>; without -o it goes
     * to a temp file that is removed on exit. */
    if (strcmp(cmd, "run") == 0) {
        if (!source_file) {
            fprintf(stderr, "%s run: missing source file\n", IRON_BINARY_NAME);
            return 1;
        }
        if (target == IRON_TARGET_CROSS) {
            fprintf(stderr, "%s run: a %s binary cannot run on this host; use `%s build --target=%s`\n",
                    IRON_BINARY_NAME, cross_target->name, IRON_BINARY_NAME, cross_target->name);
            return 1;
        }
        IronBuildOpts opts = {
            .verbose        = verbose,
            .debug_build    = debug_build,
            .debug_info     = debug_info,
            .run_after      = true,
            .run_args       = run_args,
            .run_arg_count  = run_arg_count,
            .use_raylib     = false,
            .force_comptime = force_comptime,
            .dump_ir_passes = dump_ir_passes,
            .no_optimize    = no_optimize,
            .warn_fusion_break = warn_fusion_break,
            .report_compression = report_compression,
            .report_bounds_checks = report_bounds_checks,
            .elide_checks   = elide_checks,
            .report_elided  = report_elided,
            .target         = target,
            .cross_target   = cross_target,
            .target_cpu     = target_cpu,
            .simd_mode      = simd_mode,
            .release        = release,
            .dev            = dev,
            .strict_v3      = strict_v3,
            .emit_archive   = false,
            .pkg_name       = NULL,
            .pkg_version    = NULL,
            .extra_link_flags = extra_link_flag_count > 0 ? extra_link_flags_buf : NULL,
            .extra_link_flag_count = extra_link_flag_count,
            .borrow_audit   = borrow_audit
        };
        return iron_build(source_file, output_file, opts);
    }

    if (strcmp(cmd, "check") == 0) {
        if (!source_file) {
            fprintf(stderr, "%s check: missing source file\n", IRON_BINARY_NAME);
            return 1;
        }
        iron_check_reuse_command(argc, argv);
        IronCheckOpts check_opts = { .report_borrow = report_borrow,
                                     .borrow_entry = borrow_entry, .json = format_json,
                                     .why_summary = why_summary_arg,
                                     .witness = emit_witness, .witness_dir = witness_dir,
                                     .report_caps = report_caps,
                                     .report_allocs = report_allocs,
                                     .report_panics = report_panics,
                                     .extern_header = extern_header };
        char why_file[4096];
        if (why_arg) {
            /* <file>:<line>[:<col>], the numbers taken from the right. */
            unsigned nums[2] = { 0, 0 };
            int k = 0;
            const char *end = why_arg + strlen(why_arg);
            while (k < 2) {
                const char *colon = end;
                while (colon > why_arg && colon[-1] != ':') colon--;
                if (colon == why_arg || colon == end) break;
                char *stop = NULL;
                unsigned long v = strtoul(colon, &stop, 10);
                if (stop != end || v == 0) break;
                nums[k++] = (unsigned)v;
                end = colon - 1;
            }
            if (k == 0 || (size_t)(end - why_arg) >= sizeof(why_file) || end == why_arg) {
                fprintf(stderr, "error: --why takes <file>:<line>[:<col>], not '%s'\n", why_arg);
                return 1;
            }
            memcpy(why_file, why_arg, (size_t)(end - why_arg));
            why_file[end - why_arg] = '\0';
            check_opts.why_file = why_file;
            check_opts.why_line = k == 2 ? nums[1] : nums[0];
            check_opts.why_col = k == 2 ? nums[0] : 0;
        }
        return iron_check(source_file, verbose, strict_v3, &check_opts, target);
    }

    if (strcmp(cmd, "fmt") == 0) {
        /* Phase 5 Plan 05-01 (D-15): scan argv for --check flag.
         * Supported invocations:
         *   iron fmt <file>
         *   iron fmt --check <file>
         *   iron fmt <file> --check
         * Multi-file --check deferred to v1.x. */
        bool check_mode = false;
        const char *file_arg = source_file;
        if (fmt_migrate) {
            /* `fmt --migrate-comments [--check] [paths...]` (fmt/migrate.h). */
            const char **paths = (const char **)calloc((size_t)argc, sizeof(char *));
            int np = 0;
            for (int i = 2; i < argc; i++) {
                if (strcmp(argv[i], "--check") == 0) check_mode = true;
                else if (strncmp(argv[i], "--", 2) != 0 && paths) paths[np++] = argv[i];
            }
            int rc = iron_fmt_migrate_comments(paths, np, check_mode);
            free(paths);
            return rc;
        }
        for (int i = 2; i < argc; i++)
            if (strcmp(argv[i], "--check") == 0) check_mode = true;
        if (!file_arg) {
            fprintf(stderr, "%s fmt: missing file argument\nUsage: %s fmt [--check] <file.iron>\n",
                    IRON_BINARY_NAME, IRON_BINARY_NAME);
            return 1;
        }
        return check_mode ? iron_fmt_check(file_arg) : iron_fmt(file_arg);
    }

    if (strcmp(cmd, "test") == 0) {
        /* A .iron file: build its `test` blocks and run them. A directory:
         * run every test_*.iron program in it (a file with its own main). */
        const char *path = source_file ? source_file : ".";
        size_t pl = strlen(path);
        if (pl > 5 && strcmp(path + pl - 5, ".iron") == 0) {
            char command[1100];
            snprintf(command, sizeof(command), "ironc test %s", path);
            IronTestOpts topts = { test_filter, test_fuzz, test_replay, test_allocations, test_warmup,
                                   in_package ? "iron test" : command, dev };
            return iron_test_file(path, &topts);
        }
        if (test_fuzz || test_replay || test_allocations) {
            fprintf(stderr, "error: %s takes a .iron file with `test` blocks, not a directory\n",
                    test_fuzz ? "--fuzz" : test_replay ? "--replay" : "--allocations");
            return 1;
        }
        return iron_test(path, dev);
    }

    /* A short error, as iron gives: the whole help scrolled it away. */
    fprintf(stderr, "%s: unknown command '%s'\n", IRON_BINARY_NAME, cmd);
    fprintf(stderr, "Run '%s --help' to see the commands.\n", IRON_BINARY_NAME);
    return 1;
}
