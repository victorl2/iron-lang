#ifndef IRON_CLI_TOML_H
#define IRON_CLI_TOML_H

#include <stdbool.h>
#include "cli/web_config.h"
#include "fmt/options.h"

/* Parsed representation of an iron.toml project file. */
typedef struct {
    /* [package] fields (was [project]) */
    char *name;        /* name = "..." (required) */
    char *version;     /* version = "..." (required) */
    char *entry;       /* entry = "..." (preserved for backward compat, ignored by iron) */
    char *type;        /* type = "bin" or "lib" (default "bin") */
    char *description; /* description = "..." (optional) */

    /* [package].iron — Phase 95 PIN-01: optional Cargo-style semver
     * constraint enforced by project_build.c's check_iron_version. NULL when
     * the field is absent (no constraint = no check). Heap-owned; freed
     * in iron_toml_free. */
    char *iron_constraint;
    /* [package].borrow_check: "off", "on", "strict" or "changed", forwarded
     * to ironc as the package's borrow-check default. NULL when absent
     * (off). Any other value sets `error`. */
    char *borrow_check;
    /* [package].elide_checks: "off" or "on" (#1133). "on" lets a release
     * build drop the run-time checks that eligible rules prove cannot fail
     * in fully verified code; ironc gets --elide-checks. NULL when absent
     * (off). Another value sets `error`. */
    char *elide_checks;
    /* [package].warnings_as_errors: "off" or "on" (#2078). "on" makes a
     * build, run, check or test of the package fail when its code has a
     * warning; ironc gets --warnings-as-errors. NULL when absent (off).
     * Another value sets `error`. */
    char *warnings_as_errors;
    /* [borrow].contracts: "packages" (the default) or "files": which calls
     * into a public function read its contract in iron.borrow. NULL when
     * absent; any other value sets `error`. */
    char *borrow_contracts;
    /* [package].caps: the capability bound of the package's own code
     * (manual 5.11), forwarded to ironc as `--caps=`. NULL when absent (no
     * bound). A value that is not a capability list sets `error`. */
    char *caps;
    /* [borrow].vouch_reasons: "required" (`true`) or "issue"; NULL when
     * absent or `false`. */
    char *borrow_vouch_reasons;
    /* [borrow].min_verified / min_fully_verified, the ratchet: -1 when
     * absent. ironc reads them again from the file, which it may update. */
    long  borrow_min_verified;
    long  borrow_min_fully_verified;
    /* [ml].backend: "cpu", a CUDA flavor ("cu132") or "auto", the ml
     * backend of programs that import ml (cli/ml_backend.h); iron hands it
     * to ironc as IRON_ML_BACKEND. NULL when absent (auto). ironc checks
     * the flavor against its pins; a value that is not a flavor name sets
     * `error`. */
    char *ml_backend;
    char *target_cpu;   /* [build] settings forwarded to ironc */
    char *simd;
    /* [build].check_overflow: "off" or "on" (#3613): integer overflow stops
     * the program. NULL when absent: on with --debug only. */
    char *check_overflow;
    char *dev;          /* "on" or "off": --dev; any other value sets `error` */

    /* Legacy [dependencies] table. It is no longer supported (no package
     * manager); the parser only records what it saw so the iron CLI can
     * print a migration message.
     *   legacy_deps_section: a [dependencies] header was present.
     *   legacy_dep_name:     first entry other than `raylib = true`
     *                        (heap-owned, NULL when the table was empty or
     *                        only held `raylib = true`). */
    bool   legacy_deps_section;
    char  *legacy_dep_name;
    /* [web] section (parsed in toml.c section==3 branch, Plan 02) */
    IronWebConfig web;

    /* Phase 5 Plan 05-01 (D-02, FMT-05): [fmt] section options.
     * Populated by iron_toml_parse section == 4 branch (added in Plan
     * 05-01 Task 2). Silently absent in iron.toml -> struct stays at
     * calloc-zeroed zero values, which iron_fmt_options_from_toml
     * interprets as "use defaults for each field whose value is <= 0". */
    IronFmtOptions fmt;

    /* Directory containing the iron.toml file passed to iron_toml_parse.
     * Populated by iron_toml_parse. Never NULL on a successful parse —
     * falls back to "." when path has no directory component (bare filename).
     * Freed by iron_toml_free.
     * Used by web builds to resolve [web].assets paths relative to iron.toml's
     * location rather than the shell's cwd (WEB-ASSET-04). */
    char *toml_dir;

    /* [vendor.NAME]: what the program lets the library in vendor/NAME use
     * (#3275). One table for each library, `line` where it starts; `caps` is
     * a valid capability list unless `error` is set. The tables of a
     * vendored package's own manifest have no effect in the program. */
    struct IronVendorLimit {
        char *name;
        char *caps;
        int   line;
    } *vendor;
    int vendor_count;

    /* The first error of the manifest ("line 3: ..."), or NULL: a malformed
     * value, a table or a key iron does not know ([web] warns about one and
     * [fmt] ignores it, unless it is a key of [package]). The iron CLI
     * refuses to build such a manifest, a vendored one too; the other readers
     * (fmt, the language server) ignore it. Freed by iron_toml_free. */
    char *error;
} IronProject;

/* Parse iron.toml at the given path.
 * Returns a heap-allocated IronProject on success, NULL on error.
 * Caller must free with iron_toml_free(). */
IronProject *iron_toml_parse(const char *path);

/* Free an IronProject returned by iron_toml_parse(). */
void iron_toml_free(IronProject *proj);

#endif /* IRON_CLI_TOML_H */
