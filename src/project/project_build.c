/*
 * iron project-mode commands: build, run, check, test
 *
 * Reads iron.toml, assembles the project's sources (vendored code under
 * vendor/ first, then src/), invokes ironc as a subprocess, and prints
 * Cargo-style status lines with Iron-branded orange.
 *
 * Iron has no package manager. Third-party Iron code is copied into the
 * project's vendor/ directory and compiled together with the project.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "util/os.h"
#include <errno.h>
#include <stdbool.h>

#ifdef _WIN32
#  include <windows.h>
#  include <direct.h>
#else
#  include <unistd.h>
#  include <dirent.h>
#  include <time.h>
#  include <fcntl.h>
#  include <spawn.h>
#  include <sys/wait.h>
extern char **environ;
#endif

#include "cli/json_summary.h"
#include "cli/toml.h"
#include "cli/semver.h"
#include "cli/version.h"
#include "project/color.h"
#include "project/iron_project.h"
#include "project/project_build.h"
#include "diagnostics/diagnostics.h"   /* IRON_FILE_MARKER_OPEN */
#include "cli/target.h"

/* ── Platform timing ────────────────────────────────────────────────────── */

#ifdef _WIN32
static double get_time_sec(void) {
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (double)count.QuadPart / (double)freq.QuadPart;
}
#else
static double get_time_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
#endif

/* ── find_iron_toml ─────────────────────────────────────────────────────── */

/*
 * Walk up from cwd to find iron.toml.
 * Returns malloc'd path on success, NULL if not found.
 */
static char *find_iron_toml(void) {
    char dir[4096];
    if (getcwd(dir, sizeof(dir)) == NULL) return NULL;

    while (1) {
        char path[4096 + 16];
        snprintf(path, sizeof(path), "%s/iron.toml", dir);

        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            return strdup(path);
        }

        char *sep = strrchr(dir, '/');
#ifdef _WIN32
        char *sep_win = strrchr(dir, '\\');
        if (sep_win > sep) sep = sep_win;
#endif
        if (!sep || sep == dir) break;
        *sep = '\0';
    }
    return NULL;
}

/* ── get_project_dir ────────────────────────────────────────────────────── */

/*
 * Extract directory component from iron.toml path (everything before last '/').
 * Returns malloc'd string; caller must free.
 */
static char *get_project_dir(const char *toml_path) {
    char *copy = strdup(toml_path);
    if (!copy) return NULL;
    char *sep = strrchr(copy, '/');
#ifdef _WIN32
    char *sep_win = strrchr(copy, '\\');
    if (sep_win > sep) sep = sep_win;
#endif
    if (sep) *sep = '\0';
    return copy;
}

/* ── Path lists ─────────────────────────────────────────────────────────── */

typedef struct {
    char **items;
    int    count;
    int    cap;
} PathList;

static void path_list_add(PathList *l, const char *path) {
    if (l->count >= l->cap) {
        int new_cap = l->cap == 0 ? 16 : l->cap * 2;
        char **grown = (char **)realloc(l->items, sizeof(char *) * (size_t)new_cap);
        if (!grown) return;
        l->items = grown;
        l->cap = new_cap;
    }
    char *copy = strdup(path);
    if (copy) l->items[l->count++] = copy;
}

static void path_list_free(PathList *l) {
    for (int i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

/* qsort comparator for path strings */
static int path_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool has_iron_ext(const char *name) {
    size_t n = strlen(name);
    return n > 5 && strcmp(name + n - 5, ".iron") == 0;
}

static bool is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* List the names in `dir` (excluding "." and ".."), sorted.
 * Returns 0 on success, -1 when the directory cannot be opened. */
static int list_dir_sorted(const char *dir, PathList *out) {
#ifdef _WIN32
    char pattern[4096];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        path_list_add(out, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        path_list_add(out, ent->d_name);
    }
    closedir(d);
#endif
    if (out->count > 1) {
        qsort(out->items, (size_t)out->count, sizeof(char *), path_cmp);
    }
    return 0;
}

/* ── Vendored sources ───────────────────────────────────────────────────── */

/*
 * Directories never compiled from vendor/: hidden directories (.git, ...),
 * build output, and a vendored library's own tests and examples.
 */
static bool vendor_skip_dir(const char *name) {
    return name[0] == '.' ||
           strcmp(name, "target") == 0 ||
           strcmp(name, "tests") == 0 ||
           strcmp(name, "examples") == 0;
}

/*
 * Recursively collect .iron files under `dir` into `out` (sorted, depth
 * first). A directory that holds both an iron.toml and a src/ directory is
 * a vendored Iron project: only its src/ is compiled, so a library can be
 * copied into vendor/ as-is.
 */
static void collect_vendor_dir(const char *dir, PathList *out) {
    char probe[4096];
    snprintf(probe, sizeof(probe), "%s/iron.toml", dir);
    if (is_file(probe)) {
        char src_dir[4096];
        snprintf(src_dir, sizeof(src_dir), "%s/src", dir);
        if (is_dir(src_dir)) {
            collect_vendor_dir(src_dir, out);
            return;
        }
    }

    PathList names = {0};
    if (list_dir_sorted(dir, &names) != 0) return;
    for (int i = 0; i < names.count; i++) {
        char child[4096];
        snprintf(child, sizeof(child), "%s/%s", dir, names.items[i]);
        if (is_dir(child)) {
            if (!vendor_skip_dir(names.items[i])) collect_vendor_dir(child, out);
        } else if (has_iron_ext(names.items[i])) {
            path_list_add(out, child);
        }
    }
    path_list_free(&names);
}

/* ── Project sources ────────────────────────────────────────────────────── */

/* The .iron files under `dir`, hidden directories skipped. At the top of src/, lib.iron and main.iron are left out: the
 * caller places them. */
static void collect_src_dir(const char *dir, bool top, PathList *out) {
    PathList names = {0};
    if (list_dir_sorted(dir, &names) != 0) return;
    char path[4096];
    for (int i = 0; i < names.count; i++) {
        const char *n = names.items[i];
        if (n[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, n);
        if (is_dir(path)) {
            collect_src_dir(path, false, out);
            continue;
        }
        if (!has_iron_ext(n)) continue;
        if (top && (strcmp(n, "lib.iron") == 0 || strcmp(n, "main.iron") == 0)) continue;
        if (is_file(path)) path_list_add(out, path);
    }
    path_list_free(&names);
}

/*
 * Collect the project's own .iron files: every one under src/ (manual
 * 10.2; subdirectories hold the modules `import a.b` names), lib.iron
 * first (if present), the rest sorted by path, main.iron last.
 */
static void collect_project_sources(const char *proj_dir, PathList *out) {
    char src_dir[4096];
    snprintf(src_dir, sizeof(src_dir), "%s/src", proj_dir);

    char path[4096];
    snprintf(path, sizeof(path), "%s/lib.iron", src_dir);
    if (is_file(path)) path_list_add(out, path);
    int first = out->count;
    collect_src_dir(src_dir, true, out);
    /* sorted by path (the manual's order), not directory by directory */
    if (out->count - first > 1)
        qsort(out->items + first, (size_t)(out->count - first), sizeof(char *), path_cmp);
    snprintf(path, sizeof(path), "%s/main.iron", src_dir);
    if (is_file(path)) path_list_add(out, path);
}

/* ── Source assembly ────────────────────────────────────────────────────── */

/*
 * Append one source file to a packed source (target/combined.iron,
 * target/tests.iron), under its file marker:
 *
 *     -- @file: "<rel_path>" @line: 1 @lines: <n>
 *
 * The lexer tags the file's tokens with its own path and 1-based lines, so
 * diagnostics point at src/lib.iron:2 instead of target/combined.iron:40,
 * and cross-file visibility sees distinct files. `@lines:` is the number of
 * physical lines the file takes below the marker (its own, and the line
 * break added after it): ironc, run with --packed-source, honors a marker
 * only between files, so a comment inside a file that looks like a marker
 * stays a comment.
 *
 * Returns 0 on success, -1 on failure.
 */
static int append_marked_file(FILE *out, const char *rel_path, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t cap = 8192, len = 0;
    char *text = (char *)malloc(cap);
    if (!text) { fclose(f); return -1; }
    size_t n;
    while ((n = fread(text + len, 1, cap - len, f)) > 0) {
        len += n;
        if (len == cap) {
            char *grown = (char *)realloc(text, cap * 2);
            if (!grown) { free(text); fclose(f); return -1; }
            text = grown;
            cap *= 2;
        }
    }
    int read_failed = ferror(f);
    fclose(f);
    if (read_failed) { free(text); return -1; }

    /* ironc reads the packed source as a C string: nothing after a NUL byte
     * is compiled, so nothing after it counts as a line either. */
    size_t text_len = strnlen(text, len);
    unsigned long lines = 1; /* the line break written after the file */
    for (size_t i = 0; i < text_len; i++) {
        if (text[i] == '\n') lines++;
    }
    fprintf(out, IRON_FILE_MARKER_OPEN "%s\" @line: 1 @lines: %lu\n", rel_path, lines);
    fwrite(text, 1, text_len, out);
    fprintf(out, "\n");
    free(text);
    return 0;
}

/*
 * Decide what ironc compiles for this project. A single-file project with
 * nothing vendored compiles its entry point directly. Otherwise every
 * vendored file (everything under vendor/, sorted) and every project file
 * (the .iron files in src/) is concatenated into target/combined.iron,
 * which ironc compiles as one unit.
 *
 * Writes the chosen path into source_out. Returns 0 on success, 1 on error
 * (already reported).
 */
/* A path the marker cannot quote would be compiled as part of the file
 * before it (its visibility and diagnostics); refuse it instead. */
static bool check_marker_path(const char *rel_path, bool colors) {
    if (!strpbrk(rel_path, "\"\n\r")) return true;
    char msg[4300];
    snprintf(msg, sizeof(msg), "cannot compile '%s': a source file name may not contain "
             "a double quote or a line break", rel_path);
    iron_print_error(colors, msg);
    return false;
}

/* The generated sources (target/combined.iron, target/tests.iron) are
 * written to a file of this process and renamed into place, so builds of
 * the same package running at the same time never read one another's half
 * written file. */
static FILE *open_generated(const char *final_path, char *tmp, size_t tmp_size) {
    /* <name>.<pid>.iron: still a .iron file, which ironc test requires */
    size_t stem = strlen(final_path);
    if (stem > 5 && strcmp(final_path + stem - 5, ".iron") == 0) stem -= 5;
#ifdef _WIN32
    snprintf(tmp, tmp_size, "%.*s.%lu.iron", (int)stem, final_path,
             (unsigned long)GetCurrentProcessId());
#else
    snprintf(tmp, tmp_size, "%.*s.%ld.iron", (int)stem, final_path, (long)getpid());
#endif
    FILE *f = fopen(tmp, "w");
    /* A large package is thousands of files: not a write for each. (One
     * generated file is open at a time. The buffer is given because the C
     * library may ignore the size without one.) */
    static char buffer[1 << 20];
    if (f) setvbuf(f, buffer, _IOFBF, sizeof(buffer));
    return f;
}

/* Puts tmp in place of final_path; source_out receives the file to
 * compile (final_path, or tmp itself when Windows refuses to replace a
 * file another build has open). Returns false when neither works. */
static bool publish_generated(const char *tmp, const char *final_path,
                              char *source_out, size_t source_out_size) {
#ifdef _WIN32
    if (MoveFileExA(tmp, final_path, MOVEFILE_REPLACE_EXISTING)) {
        snprintf(source_out, source_out_size, "%s", final_path);
        return true;
    }
    snprintf(source_out, source_out_size, "%s", tmp);
    return true;
#else
    if (rename(tmp, final_path) == 0) {
        snprintf(source_out, source_out_size, "%s", final_path);
        return true;
    }
    remove(tmp);
    return false;
#endif
}

/* Removes the temporary file publish_generated left to compile, if any. */
static void unpublish_generated(const char *source, const char *final_path) {
    if (strcmp(source, final_path) != 0) remove(source);
}

static int assemble_sources(const IronProject *proj, const char *proj_dir,
                            const char *entry_path, bool colors,
                            char *source_out, size_t source_out_size) {
    PathList vendor_files = {0};
    char vendor_dir[4096];
    snprintf(vendor_dir, sizeof(vendor_dir), "%s/vendor", proj_dir);
    if (is_dir(vendor_dir)) collect_vendor_dir(vendor_dir, &vendor_files);

    PathList project_files = {0};
    collect_project_sources(proj_dir, &project_files);

    if (vendor_files.count == 0 && project_files.count <= 1) {
        snprintf(source_out, source_out_size, "%s", entry_path);
        path_list_free(&vendor_files);
        path_list_free(&project_files);
        return 0;
    }

    size_t proj_prefix = strlen(proj_dir) + 1;  /* strip "<proj_dir>/" */
    for (int g = 0; g < 2; g++) {
        PathList *l = g ? &project_files : &vendor_files;
        for (int i = 0; i < l->count; i++) {
            if (!check_marker_path(l->items[i] + proj_prefix, colors)) {
                path_list_free(&vendor_files);
                path_list_free(&project_files);
                return 1;
            }
        }
    }

    char target_dir[4096];
    snprintf(target_dir, sizeof(target_dir), "%s/target", proj_dir);
#ifdef _WIN32
    _mkdir(target_dir);
#else
    if (mkdir(target_dir, 0755) != 0 && errno != EEXIST) {
        char msg[4200];
        snprintf(msg, sizeof(msg), "cannot create target/: %s", strerror(errno));
        iron_print_error(colors, msg);
        path_list_free(&vendor_files);
        path_list_free(&project_files);
        return 1;
    }
#endif

    char final_path[4096], tmp_path[4200];
    snprintf(final_path, sizeof(final_path), "%s/target/combined.iron", proj_dir);
    FILE *combined = open_generated(final_path, tmp_path, sizeof(tmp_path));
    if (!combined) {
        iron_print_error(colors, "cannot create target/combined.iron");
        path_list_free(&vendor_files);
        path_list_free(&project_files);
        return 1;
    }

    int ret = 0;
    for (int i = 0; i < vendor_files.count && ret == 0; i++) {
        fprintf(combined, "-- vendor: %s\n", vendor_files.items[i] + proj_prefix);
        if (append_marked_file(combined, vendor_files.items[i] + proj_prefix,
                               vendor_files.items[i]) != 0) {
            char msg[4200];
            snprintf(msg, sizeof(msg), "cannot read vendored file %s",
                     vendor_files.items[i] + proj_prefix);
            iron_print_error(colors, msg);
            ret = 1;
        }
    }
    if (ret == 0) {
        fprintf(combined, "-- project: %s\n", proj->name);
        for (int i = 0; i < project_files.count && ret == 0; i++) {
            if (append_marked_file(combined, project_files.items[i] + proj_prefix,
                                   project_files.items[i]) != 0) {
                char msg[4200];
                snprintf(msg, sizeof(msg), "cannot read %s: %s",
                         project_files.items[i] + proj_prefix, strerror(errno));
                iron_print_error(colors, msg);
                ret = 1;
            }
        }
    }

    if (fclose(combined) != 0 && ret == 0) {
        iron_print_error(colors, "cannot write target/combined.iron");
        ret = 1;
    }
    if (ret == 0 && !publish_generated(tmp_path, final_path, source_out, source_out_size)) {
        iron_print_error(colors, "cannot create target/combined.iron");
        ret = 1;
    }
    if (ret != 0) remove(tmp_path);
    path_list_free(&vendor_files);
    path_list_free(&project_files);
    return ret;
}

/* ── Legacy [dependencies] ──────────────────────────────────────────────── */

/*
 * Iron has no package manager, so [dependencies] is not supported. An empty
 * table (the old `iron init` template) or `raylib = true` (raylib is enabled
 * by `import raylib`) only warns; any real entry is an error that points at
 * vendoring. Returns 1 when the build must stop.
 */
static int check_legacy_dependencies(const IronProject *proj, bool colors) {
    if (!proj->legacy_deps_section) return 0;

    if (proj->legacy_dep_name) {
        char msg[1024];
        snprintf(msg, sizeof(msg),
                 "iron.toml declares dependency '%s', but Iron has no package manager.",
                 proj->legacy_dep_name);
        iron_print_error(colors, msg);
        fprintf(stderr,
                "  hint: copy the library's source into vendor/%s/ and remove the\n"
                "        [dependencies] table. `iron build` compiles everything under\n"
                "        vendor/ together with your project.\n"
                "        See https://ironlang.dev/guide/#vendoring\n",
                proj->legacy_dep_name);
        return 1;
    }

    iron_print_warning(colors,
        "[dependencies] in iron.toml is ignored: Iron has no package manager. "
        "Remove the table (raylib is enabled by `import raylib`).");
    return 0;
}

/* ── check_iron_version (Phase 95 PIN-02 / PIN-03) ─────────────────────────
 *
 * Compares the running compiler's IRON_VERSION_STRING against
 * proj->iron_constraint. Fail-fast: returns 1 with the locked error message
 * printed to stderr if the constraint is malformed or unsatisfied.
 * Returns 0 when:
 *   - proj->iron_constraint is NULL or empty (PIN-04: no field = no check)
 *   - the constraint parses and the running compiler satisfies it
 *
 * Locked error message (verbatim per 95-CONTEXT.md):
 *   error: <pkg> requires iron <constraint>, but you have <current>. Run
 *   'curl --proto =https --tlsv1.2 -sSfL https://ironlang.dev/install.sh |
 *   sh -s -- --version <suggested>' to update.
 *
 * When the installed compiler is too new (only upper bounds fail), the
 * install hint would name the version the user already has, so the message
 * states the constraint instead.
 *
 * Scope: the check is an error for `iron build` and `iron run`. `iron check`
 * reports it as a warning (as_warning) so contributors can still iterate on
 * a package whose pin has drifted from their toolchain, but are told about
 * it.
 */
static int check_iron_version(const IronProject *proj, bool colors,
                              bool as_warning) {
    if (!proj->iron_constraint || proj->iron_constraint[0] == '\0') {
        return 0;  /* PIN-04: missing/empty field is permitted */
    }

    IronSemverConstraint *c = iron_semver_parse(proj->iron_constraint);
    if (!c) {
        char msg[1024];
        snprintf(msg, sizeof(msg),
                 "invalid iron version constraint in iron.toml: '%s'",
                 proj->iron_constraint);
        iron_print_error(colors, msg);
        fprintf(stderr,
                "  hint: use a Cargo-style semver constraint, e.g. "
                "iron = \">= 3.2.0\" or iron = \">= 3.0.0, < 4.0.0\".\n");
        return 1;
    }

    if (iron_semver_satisfies(c, IRON_VERSION_STRING)) {
        iron_semver_free(c);
        return 0;
    }

    const char *suggested = iron_semver_suggest_version(c);
    char msg[2048];
    if (suggested && iron_semver_below_lower_bound(c, IRON_VERSION_STRING)) {
        snprintf(msg, sizeof(msg),
                 "%s requires iron %s, but you have %s. Run 'curl --proto =https --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh -s -- --version %s' to update.",
                 proj->name,
                 proj->iron_constraint,
                 IRON_VERSION_STRING,
                 suggested);
    } else {
        snprintf(msg, sizeof(msg),
                 "%s requires iron %s, but you have %s, which is newer. Install an iron release that satisfies '%s'.",
                 proj->name,
                 proj->iron_constraint,
                 IRON_VERSION_STRING,
                 proj->iron_constraint);
    }
    iron_semver_free(c);
    if (as_warning) {
        iron_print_warning(colors, msg);
        return 0;
    }
    iron_print_error(colors, msg);
    return 1;
}

/* What iron.toml must hold for iron to use it: well-formed [package]
 * strings, a name that is a single path component (the binary is
 * target/<name>, the archive target/lib<name>.a), and a known type.
 * Returns false after reporting the problem. */
static bool manifest_usable(const IronProject *proj, bool colors) {
    char msg[1200];
    if (proj->error) {
        snprintf(msg, sizeof(msg), "invalid iron.toml: %s", proj->error);
        iron_print_error(colors, msg);
        /* The key may be one of the newer compiler the package asks for. */
        if (proj->name) check_iron_version(proj, colors, true);
        return false;
    }
    const char *n = proj->name;
    bool ok = n && n[0] && strcmp(n, ".") != 0 && strcmp(n, "..") != 0;
    for (const char *c = n; ok && *c; c++)
        ok = (unsigned char)*c >= 0x20 && *c != 0x7f && !strchr("/\\:\"<>|?*", *c);
    if (!ok) {
        snprintf(msg, sizeof(msg), "invalid package name '%.200s' in iron.toml: it names the "
                 "output file, so it may not be empty, '.' or '..', or contain / \\ : \" < > | ? * "
                 "or control characters", n ? n : "");
        iron_print_error(colors, msg);
        return false;
    }
    if (proj->type && strcmp(proj->type, "bin") != 0 && strcmp(proj->type, "lib") != 0) {
        snprintf(msg, sizeof(msg), "invalid package type '%.200s' in iron.toml: use \"bin\" or \"lib\"",
                 proj->type);
        iron_print_error(colors, msg);
        return false;
    }
    return true;
}

/* ── Borrow-check enforcement ───────────────────────────────────────────── */

static bool is_borrow_flag(const char *arg) {
    return strcmp(arg, "--borrow-check") == 0 || strcmp(arg, "--no-borrow-check") == 0 ||
           strncmp(arg, "--borrow-check=", 15) == 0 ||
           strcmp(arg, "--report-borrow") == 0 || strncmp(arg, "--report-borrow=", 16) == 0 ||
           strncmp(arg, "--borrow-entry=", 15) == 0 ||
           strcmp(arg, "--format") == 0 || strncmp(arg, "--format=", 9) == 0 ||
           strncmp(arg, "--why=", 6) == 0 || strncmp(arg, "--why-summary=", 14) == 0 ||
           strcmp(arg, "--emit-witness") == 0 || strncmp(arg, "--emit-witness=", 15) == 0 ||
           strcmp(arg, "--report-allocs") == 0 || strncmp(arg, "--report-allocs=", 16) == 0 ||
           strcmp(arg, "--report-panics") == 0 || strncmp(arg, "--report-panics=", 16) == 0 ||
           strcmp(arg, "--report-caps") == 0 || strncmp(arg, "--report-caps=", 14) == 0 ||
           strncmp(arg, "--extern-header=", 16) == 0 ||
           strcmp(arg, "--no-borrow-cache") == 0 || strcmp(arg, "--update-contracts") == 0 ||
           strcmp(arg, "--elide-checks") == 0 || strcmp(arg, "--no-elide-checks") == 0 ||
           strcmp(arg, "--check-overflow") == 0 || strcmp(arg, "--no-check-overflow") == 0 ||
           strcmp(arg, "--warnings-as-errors") == 0 || strcmp(arg, "--no-warnings-as-errors") == 0 ||
           strcmp(arg, "--update-ratchet") == 0;
}

/* ── Lines changed since a git revision (`borrow_check = "changed"`) ─────── */

/* A revision as git takes it, and nothing a shell would read. */
static bool safe_revision(const char *rev) {
    if (!rev || !rev[0] || rev[0] == '-') return false;
    for (const char *c = rev; *c; c++)
        if (!isalnum((unsigned char)*c) && !strchr("._/~^@{}-+", *c)) return false;
    return true;
}

#ifdef _WIN32
#define GIT_QUIET " 2>NUL"
#else
#define GIT_QUIET " 2>/dev/null"
#endif

/* Runs a git command in `dir` and appends each line of its output to
 * `lines`. False when git cannot run or fails. */
static bool git_lines(const char *dir, const char *args, PathList *lines) {
    char cmd[8600];
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" %s" GIT_QUIET, dir, args);
#ifdef _WIN32
    char line_cmd[8700];   /* cmd.exe strips the outer quotes of the line */
    snprintf(line_cmd, sizeof(line_cmd), "\"%s\"", cmd);
    FILE *p = popen(line_cmd, "r");
#else
    FILE *p = popen(cmd, "r");
#endif
    if (!p) return false;
    char line[4400];
    while (fgets(line, sizeof(line), p)) {
        line[strcspn(line, "\r\n")] = '\0';
        path_list_add(lines, line);
    }
    return pclose(p) == 0;
}

/* Writes the lines of the package that differ from the merge base of `base`
 * and HEAD (the working tree, committed or not, and files git does not
 * track) to target/borrow-changed, in the form borrow_config.h reads, and
 * the file's path to `out`. */
static bool write_changed_lines(const char *proj_dir, const char *base, char *out, size_t size,
                                bool colors) {
    char msg[4600];
    if (!safe_revision(base)) {
        snprintf(msg, sizeof(msg), "--borrow-base: '%.200s' is not a git revision", base);
        iron_print_error(colors, msg);
        return false;
    }
    PathList mb = {0}, diff = {0}, untracked = {0};
    char args[600];
    snprintf(args, sizeof(args), "merge-base %s HEAD", base);
    bool ok = git_lines(proj_dir, args, &mb) && mb.count == 1;
    if (ok) {
        snprintf(args, sizeof(args),
                 "diff -U0 --no-color --no-ext-diff --no-renames --relative %s -- .", mb.items[0]);
        ok = git_lines(proj_dir, args, &diff) &&
             git_lines(proj_dir, "ls-files --others --exclude-standard -- .", &untracked);
    }
    if (!ok) {
        snprintf(msg, sizeof(msg),
                 "the borrow checker compares with git revision '%.200s', and git could not: "
                 "is the package in a git repository with that revision?", base);
        iron_print_error(colors, msg);
        path_list_free(&mb); path_list_free(&diff); path_list_free(&untracked);
        return false;
    }
    char target_dir[4200];
    snprintf(target_dir, sizeof(target_dir), "%s/target", proj_dir);
#ifdef _WIN32
    _mkdir(target_dir);
#else
    mkdir(target_dir, 0755);
#endif
    snprintf(out, size, "%s/borrow-changed", target_dir);
    FILE *f = fopen(out, "w");
    if (!f) {
        snprintf(msg, sizeof(msg), "cannot write %.4000s", out);
        iron_print_error(colors, msg);
        path_list_free(&mb); path_list_free(&diff); path_list_free(&untracked);
        return false;
    }
    const char *file = NULL;
    for (int i = 0; i < diff.count; i++) {
        const char *l = diff.items[i];
        if (strncmp(l, "+++ ", 4) == 0) {
            file = strncmp(l + 4, "b/", 2) == 0 ? l + 6 : NULL;   /* NULL: /dev/null */
            continue;
        }
        if (!file || strncmp(l, "@@ ", 3) != 0) continue;
        const char *plus = strstr(l, " +");
        if (!plus) continue;
        char *end = NULL;
        unsigned long start = strtoul(plus + 2, &end, 10), count = 1;
        if (end && *end == ',') count = strtoul(end + 1, NULL, 10);
        /* Lines only removed: the declaration around the place they were. */
        unsigned long first = start ? start : 1;
        unsigned long last = count ? start + count - 1 : start + 1;
        if (last < first) last = first;
        fprintf(f, "%s %lu %lu\n", file, first, last);
    }
    for (int i = 0; i < untracked.count; i++) fprintf(f, "%s *\n", untracked.items[i]);
    fclose(f);
    path_list_free(&mb); path_list_free(&diff); path_list_free(&untracked);
    return true;
}

/* The vendored packages (a directory with an iron.toml and a src/, as
 * collect_vendor_dir reads them) that set borrow_check: one
 * `--borrow-check-path=<dir>/=<mode>` per package. Returns false, with the
 * error printed, when a vendored manifest gives an invalid value. */
static bool vendor_borrow_rules(const char *dir, size_t proj_prefix, bool contracts,
                                PathList *args, bool colors) {
    char probe[4096];
    snprintf(probe, sizeof(probe), "%s/iron.toml", dir);
    if (is_file(probe)) {
        char src_dir[4096];
        snprintf(src_dir, sizeof(src_dir), "%s/src", dir);
        if (is_dir(src_dir)) {
            IronProject *vp = iron_toml_parse(probe);
            bool ok = true;
            if (vp && vp->error) {
                /* Whatever is wrong with it, a limit it states may be lost. */
                char msg[4700];
                snprintf(msg, sizeof(msg), "invalid %s: %s", probe + proj_prefix, vp->error);
                iron_print_error(colors, msg);
                ok = false;
            } else if (vp && vp->caps) {
                char rule[4400];
                snprintf(rule, sizeof(rule), "--caps-path=%s/=%s", dir + proj_prefix, vp->caps);
                path_list_add(args, rule);
            }
            if (ok && vp && vp->borrow_check) {
                if (strcmp(vp->borrow_check, "off") != 0 && strcmp(vp->borrow_check, "on") != 0 &&
                    strcmp(vp->borrow_check, "strict") != 0) {
                    char msg[4400];
                    snprintf(msg, sizeof(msg), "invalid %s: borrow_check must be \"off\", \"on\" "
                             "or \"strict\" (E0373)", probe + proj_prefix);
                    iron_print_error(colors, msg);
                    ok = false;
                } else {
                    char rule[4400];
                    snprintf(rule, sizeof(rule), "--borrow-check-path=%s/=%s",
                             dir + proj_prefix, vp->borrow_check);
                    path_list_add(args, rule);
                }
            }
            /* Its contracts, when it keeps them (borrow_contract.h). */
            char contract[4200];
            snprintf(contract, sizeof(contract), "%s/iron.borrow", dir);
            if (ok && contracts && is_file(contract)) {
                char rule[8600];
                snprintf(rule, sizeof(rule), "--borrow-contract-path=%s/=%s",
                         dir + proj_prefix, contract);
                path_list_add(args, rule);
            }
            if (vp) iron_toml_free(vp);
            return ok;
        }
    }
    PathList names = {0};
    if (list_dir_sorted(dir, &names) != 0) return true;
    bool ok = true;
    for (int i = 0; i < names.count && ok; i++) {
        char child[4096];
        snprintf(child, sizeof(child), "%s/%s", dir, names.items[i]);
        if (is_dir(child) && !vendor_skip_dir(names.items[i]))
            ok = vendor_borrow_rules(child, proj_prefix, contracts, args, colors);
    }
    path_list_free(&names);
    return ok;
}

/* The program's limits on vendored libraries (manual 5.11): one
 * `--caps-limit=vendor/<name>/=<list>` for each [vendor.NAME] table. A name
 * is looked up among the entries of vendor/ and not opened as a path: on a
 * file system that ignores case, `[vendor.CSV]` would otherwise be accepted
 * and limit nothing, since the files are called vendor/csv/. */
static bool vendor_limits(const IronProject *proj, const char *vendor_dir, PathList *args,
                          bool colors) {
    PathList names = {0};
    if (proj->vendor_count > 0 && is_dir(vendor_dir)) list_dir_sorted(vendor_dir, &names);
    bool ok = true;
    for (int i = 0; i < proj->vendor_count; i++) {
        const char *name = proj->vendor[i].name;
        bool found = false;
        for (int k = 0; !found && k < names.count; k++) {
            if (strcmp(names.items[k], name) != 0 || vendor_skip_dir(name)) continue;
            char path[4400];
            snprintf(path, sizeof(path), "%s/%s", vendor_dir, name);
            found = is_dir(path);
        }
        if (!found) {
            char msg[1200];
            snprintf(msg, sizeof(msg), "invalid iron.toml: line %d: [vendor.%.200s] limits a library "
                     "that is not there: no directory vendor/%.200s is compiled with the package",
                     proj->vendor[i].line, name, name);
            iron_print_error(colors, msg);
            ok = false;
            continue;
        }
        char arg[4400];
        snprintf(arg, sizeof(arg), "--caps-limit=vendor/%s/=%s", name, proj->vendor[i].caps);
        path_list_add(args, arg);
    }
    path_list_free(&names);
    return ok;
}

/* The borrow-check arguments of an ironc invocation on a package. The
 * package default is the manifest's borrow_check, replaced by a flag given
 * on the command line (the last one wins, as in ironc). Vendored code never
 * takes the package default: it is off unless its own manifest says
 * otherwise. A hint on a declaration outranks all of this. */
static bool add_borrow_args(const IronProject *proj, const char *proj_dir,
                            int argc, char **argv, bool forward_flags, bool contracts,
                            bool check, PathList *args, bool colors) {
    if (proj->borrow_check) {
        char def[64];
        snprintf(def, sizeof(def), "--borrow-check=%s", proj->borrow_check);
        path_list_add(args, def);
    }
    /* elide_checks (#1133): ironc acts on it only in a release build; a
     * flag on the command line comes later and wins. */
    if (proj->elide_checks && strcmp(proj->elide_checks, "on") == 0)
        path_list_add(args, "--elide-checks");
    /* warnings_as_errors (#2078), for the package's code and its tests; a
     * flag on the command line comes later and wins. */
    if (proj->warnings_as_errors && strcmp(proj->warnings_as_errors, "on") == 0)
        path_list_add(args, "--warnings-as-errors");
    /* check_overflow (#3613) replaces what the build mode says, for the
     * package, its tests and its vendored code; a flag on the command line
     * comes later and wins. */
    if (proj->check_overflow && !check)
        path_list_add(args, strcmp(proj->check_overflow, "on") == 0 ? "--check-overflow"
                                                                    : "--no-check-overflow");
    /* The capability bound of the package's own code (manual 5.11). Tests
     * and vendored code do not take it; a vendored package with a `caps`
     * of its own follows that. */
    if (proj->caps) {
        char def[160];
        snprintf(def, sizeof(def), "--caps=%s", proj->caps);
        path_list_add(args, def);
        path_list_add(args, "--caps-path=tests/=all");
    }
    /* `borrow_check = "changed"`, unless a flag says otherwise (the last
     * one wins), and `--borrow-base`: the lines changed since the base. */
    bool changed = proj->borrow_check && strcmp(proj->borrow_check, "changed") == 0;
    const char *base = NULL;
    bool updating_ratchet = false;
    for (int i = 2; i < argc && strcmp(argv[i], "--") != 0; i++) {
        if (strcmp(argv[i], "--borrow-check") == 0 || strcmp(argv[i], "--no-borrow-check") == 0)
            changed = false;
        else if (strncmp(argv[i], "--borrow-check=", 15) == 0)
            changed = strcmp(argv[i] + 15, "changed") == 0;
        else if (strncmp(argv[i], "--borrow-base=", 14) == 0)
            base = argv[i] + 14;
        else if (strcmp(argv[i], "--borrow-base") == 0 && i + 1 < argc)
            base = argv[++i];
        else if (strcmp(argv[i], "--update-ratchet") == 0)
            updating_ratchet = true;
    }
    if (changed || base) {
        char file[4300];
        if (!write_changed_lines(proj_dir, base ? base : "HEAD", file, sizeof(file), colors))
            return false;
        char arg[4400];
        snprintf(arg, sizeof(arg), "--borrow-changed=%s", file);
        path_list_add(args, arg);
    }
    /* Reasons on vouches, and under `iron check` the ratchet (manual
     * 6.9.18). */
    if (proj->borrow_vouch_reasons) {
        char arg[96];
        snprintf(arg, sizeof(arg), "--borrow-vouch-reasons=%s", proj->borrow_vouch_reasons);
        path_list_add(args, arg);
    }
    if (check && (updating_ratchet || proj->borrow_min_verified >= 0 ||
                  proj->borrow_min_fully_verified >= 0)) {
        char arg[4300];
        snprintf(arg, sizeof(arg), "--borrow-ratchet=%s/iron.toml", proj_dir);
        path_list_add(args, arg);
    }
    /* Results of the borrow checker are kept with the package's other
     * build products; `--no-borrow-cache` makes ironc ignore the directory. */
    char cache_dir[4200];
    snprintf(cache_dir, sizeof(cache_dir), "--borrow-cache-dir=%s/target/.iron-cache/borrow",
             proj_dir);
    path_list_add(args, cache_dir);
    /* And the results of whole commands (cli/result_cache.h). */
    snprintf(cache_dir, sizeof(cache_dir), "--result-cache-dir=%s/target/.iron-cache/results",
             proj_dir);
    path_list_add(args, cache_dir);
    /* The package's borrow-check contracts (manual 6.9.17): read when the
     * file exists, written by `iron check --update-contracts`. */
    char contract[4200];
    snprintf(contract, sizeof(contract), "%s/iron.borrow", proj_dir);
    bool updating = false;
    for (int i = 2; i < argc && strcmp(argv[i], "--") != 0; i++)
        if (strcmp(argv[i], "--update-contracts") == 0) updating = true;
    /* A test run is not where a contract is kept up to date: standalone
     * test programs hold only part of the package. */
    if (contracts && (updating || is_file(contract))) {
        char arg[4300];
        snprintf(arg, sizeof(arg), "--borrow-contract=%s", contract);
        path_list_add(args, arg);
        if (proj->borrow_contracts && strcmp(proj->borrow_contracts, "files") == 0)
            path_list_add(args, "--borrow-contract-files");
    }
    /* cmd_build forwards its flags itself, after this default. */
    for (int i = 2; forward_flags && i < argc && strcmp(argv[i], "--") != 0; i++)
        if (is_borrow_flag(argv[i])) path_list_add(args, argv[i]);
    char vendor_dir[4096];
    snprintf(vendor_dir, sizeof(vendor_dir), "%s/vendor", proj_dir);
    if (!vendor_limits(proj, vendor_dir, args, colors)) return false;
    if (!is_dir(vendor_dir)) return true;
    path_list_add(args, "--borrow-check-path=vendor/=off");
    if (proj->caps) path_list_add(args, "--caps-path=vendor/=all");
    return vendor_borrow_rules(vendor_dir, strlen(proj_dir) + 1, contracts, args, colors);
}

static bool option_takes_value(const char *arg) {
    return strcmp(arg, "-o") == 0 || strcmp(arg, "--output") == 0 ||
           strcmp(arg, "--target") == 0 || strcmp(arg, "--target-cpu") == 0 ||
           strcmp(arg, "--simd") == 0 || strcmp(arg, "--borrow-base") == 0 ||
           strcmp(arg, "--ml-backend") == 0 || strcmp(arg, "--fuzz") == 0 ||
           strcmp(arg, "--replay") == 0;
}

static bool is_link_flag(const char *arg) {
    return arg[0] == '-' && (arg[1] == 'L' || arg[1] == 'l') && arg[2] != '\0';
}

/* --build-manifest[=FILE], --build-manifest-value=, --check-build-manifest=
 * (cli/build_manifest.h). */
static bool is_manifest_flag(const char *arg) {
    return strncmp(arg, "--build-manifest", 16) == 0 ||
           strncmp(arg, "--check-build-manifest", 22) == 0;
}

/* Reject any flag in argv[2..] (up to a `--` separator) that is not in
 * allowed[] (NULL-terminated), and more than max_positional arguments
 * that are not flags. Both used to be ignored silently. */
static int reject_unknown_args(const char *cmd, int argc, char **argv,
                               const char *const *allowed, int max_positional) {
    int positional = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) break;
        if (argv[i][0] != '-' || argv[i][1] == '\0') {
            if (++positional > max_positional) {
                fprintf(stderr, "error: unexpected argument '%s' for 'iron %s'\n", argv[i], cmd);
                if (strcmp(cmd, "run") == 0)
                    fprintf(stderr, "  = help: pass arguments to the program after --: "
                                    "iron run -- %s\n", argv[i]);
                else if (strcmp(cmd, "test") != 0)
                    fprintf(stderr, "  = help: in a package, `iron %s` takes no file; "
                                    "pass a .iron file to %s one file\n", cmd, cmd);
                return 1;
            }
            continue;
        }
        bool ok = is_link_flag(argv[i]) && (strcmp(cmd, "build") == 0 || strcmp(cmd, "run") == 0);
        for (int k = 0; allowed[k]; k++) {
            size_t al = strlen(allowed[k]);
            /* "--flag=" entries accept any value. */
            if (allowed[k][al - 1] == '=' ? strncmp(argv[i], allowed[k], al) == 0
                                          : strcmp(argv[i], allowed[k]) == 0) { ok = true; break; }
        }
        if (!ok) {
            fprintf(stderr, "error: unknown flag '%s' for 'iron %s'\n", argv[i], cmd);
            return 1;
        }
        if (option_takes_value(argv[i])) {
            if (i + 1 >= argc || strcmp(argv[i + 1], "--") == 0) {
                fprintf(stderr, "error: %s requires a value\n", argv[i]);
                return 1;
            }
            i++;
        }
    }
    return 0;
}

/* ── cmd_build (handles both build and run) ─────────────────────────────── */

/* ── iron debug (#312) ──────────────────────────────────────────────── */

static bool g_debug_session = false;   /* cmd_build: debug instead of run */
static const char *g_debugger = NULL;  /* "gdb", "lldb", or NULL: default */

static bool debug_file_exists(const char *p) {
    struct stat st;
    return p && stat(p, &st) == 0;
}

/* The path of `tool` on PATH into buf; false when it is not there. */
/* Windows: lldb.exe runs only with liblldb.dll beside it; the copy in
 * Visual Studio's LLVM (and the Build Tools') has none and fails to
 * start. True for any other tool or OS. */
static bool debug_windows_lldb_runs(const char *tool, const char *exe) {
#ifdef _WIN32
    if (strcmp(tool, "lldb") != 0) return true;
    char dll[4200];
    const char *slash = strrchr(exe, '/');
    const char *bs = strrchr(exe, '\\');
    if (bs > slash) slash = bs;
    if (!slash) return true;
    snprintf(dll, sizeof(dll), "%.*s/liblldb.dll", (int)(slash - exe), exe);
    return debug_file_exists(dll);
#else
    (void)tool; (void)exe;
    return true;
#endif
}

static bool debug_which(const char *tool, char *buf, size_t size) {
    const char *path = getenv("PATH");
    if (!path) return false;
#ifdef _WIN32
    const char sep = ';';
    const char *ext = ".exe";
#else
    const char sep = ':';
    const char *ext = "";
#endif
    for (const char *p = path; *p;) {
        const char *e = strchr(p, sep);
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n > 0 && n + strlen(tool) + 8 < size) {
            snprintf(buf, size, "%.*s/%s%s", (int)n, p, tool, ext);
            if (debug_file_exists(buf) && debug_windows_lldb_runs(tool, buf)) return true;
        }
        if (!e) break;
        p = e + 1;
    }
#ifdef _WIN32
    /* LLVM's installer puts lldb in Program Files without touching PATH
     * unless asked to (#388). */
    if (strcmp(tool, "lldb") == 0) {
        const char *roots[] = { getenv("ProgramFiles"), getenv("ProgramW6432"), NULL, NULL };
        char local[4096];
        const char *la = getenv("LOCALAPPDATA");
        if (la) { snprintf(local, sizeof(local), "%s\\Programs", la); roots[2] = local; }
        for (int i = 0; i < 3; i++) {
            if (!roots[i]) continue;
            snprintf(buf, size, "%s\\LLVM\\bin\\lldb.exe", roots[i]);
            if (debug_file_exists(buf) && debug_windows_lldb_runs(tool, buf)) return true;
        }
    }
#endif
    return false;
}

/* Run argv (argv[0] a path or a name on PATH) with its stderr discarded;
 * the first line of its output goes to out. Returns the exit status
 * (-1: it could not run). */
static int debug_probe(char *const argv[], char *out, size_t size) {
    if (size) out[0] = '\0';
    fflush(NULL);
#ifdef _WIN32
    char cmd[8192];
    int n = 0;
    for (int i = 0; argv[i] && n < (int)sizeof(cmd) - 16; i++) {
        /* Quote each argument; inner quotes are backslash escaped. */
        n += snprintf(cmd + n, sizeof(cmd) - (size_t)n, i ? " \"" : "\"");
        for (const char *c = argv[i]; *c && n < (int)sizeof(cmd) - 16; c++) {
            if (*c == '"') cmd[n++] = '\\';
            cmd[n++] = *c;
        }
        n += snprintf(cmd + n, sizeof(cmd) - (size_t)n, "\"");
    }
    snprintf(cmd + n, sizeof(cmd) - (size_t)n, " 2>NUL");
    /* cmd.exe strips the outer quotes of a line that starts with one. */
    char line_cmd[8300];
    snprintf(line_cmd, sizeof(line_cmd), "\"%s\"", cmd);
    FILE *p = _popen(line_cmd, "r");
    if (!p) return -1;
    char line[512];
    bool first = true;
    while (fgets(line, sizeof(line), p)) {
        if (first && size) {
            line[strcspn(line, "\r\n")] = '\0';
            snprintf(out, size, "%s", line);
        }
        first = false;
    }
    return _pclose(p);
#else
    int fds[2];
    if (pipe(fds) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) { close(fds[0]); return -1; }
    char buf[1024];
    size_t used = 0;
    ssize_t got;
    while ((got = read(fds[0], buf + used, sizeof(buf) - 1 - used)) > 0) {
        used += (size_t)got;
        if (used == sizeof(buf) - 1) {   /* keep draining; only the start matters */
            char sink[512];
            while (read(fds[0], sink, sizeof(sink)) > 0) {}
            break;
        }
    }
    close(fds[0]);
    buf[used] = '\0';
    buf[strcspn(buf, "\r\n")] = '\0';
    if (size) snprintf(out, size, "%s", buf);
    int st;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
}

#ifdef __APPLE__
/* macOS: /usr/bin/lldb and /usr/bin/python3 are placeholders that work
 * only once the Xcode Command Line Tools (or Xcode) are installed; before
 * that, running one opens the installer instead. */
static bool debug_xcode_tools_installed(void) {
    char dir[1024];
    char *argv[] = { "/usr/bin/xcode-select", "-p", NULL };
    return debug_probe(argv, dir, sizeof(dir)) == 0 && dir[0] &&
           debug_file_exists(dir);
}

static bool debug_is_xcode_shim(const char *path) {
    return strncmp(path, "/usr/bin/", 9) == 0 && !debug_xcode_tools_installed();
}
#endif

/* `tool` is on PATH and can run (not a macOS placeholder). */
static bool debug_usable(const char *tool) {
    char path[4096];
    if (!debug_which(tool, path, sizeof(path))) return false;
#ifdef __APPLE__
    if (debug_is_xcode_shim(path)) return false;
#endif
    return true;
}

/* How to install `tool` (gdb, lldb, python3) on this OS: one or more
 * lines, each starting with two spaces. */
static void debug_install_hint_text(const char *tool, char *buf, size_t size) {
    bool py = strcmp(tool, "python3") == 0;
#if defined(__APPLE__)
    if (strcmp(tool, "gdb") == 0) {
        snprintf(buf, size, "  on macOS, use lldb instead: it comes with the Xcode Command Line Tools\n"
                            "  (xcode-select --install); `iron debug` picks it by default\n");
    } else {
        snprintf(buf, size, "  %s comes with the Xcode Command Line Tools; install them with:\n"
                            "    xcode-select --install\n%s", py ? "Python 3" : tool,
                 py ? "  (or install Python 3 from https://www.python.org or Homebrew)\n" : "");
    }
#elif defined(_WIN32)
    if (py) {
        snprintf(buf, size, "  install Python 3 from https://www.python.org/downloads/ or with:\n"
                            "    winget install Python.Python.3.12\n"
                            "  (the Microsoft Store `python` alias that only opens the Store does not count)\n");
    } else if (strcmp(tool, "lldb") == 0) {
        snprintf(buf, size, "  LLVM for Windows includes lldb and lldb-dap; install it with:\n"
                            "    winget install LLVM.LLVM\n"
                            "  (add its matching Python runtime to PATH; LLVM 20.1.8 needs Python.Python.3.10)\n");
    } else {
        snprintf(buf, size, "  on Windows, use lldb instead: it comes with LLVM (winget install LLVM.LLVM)\n");
    }
#else
    snprintf(buf, size, "  install it with your package manager:\n"
                        "    sudo apt install %s       (Debian, Ubuntu)\n"
                        "    sudo dnf install %s       (Fedora, RHEL, Rocky)\n"
                        "    sudo pacman -S %s         (Arch)\n",
             tool, tool, py ? "python" : tool);
#endif
}

static void debug_install_hint(FILE *out, const char *tool) {
    char buf[1024];
    debug_install_hint_text(tool, buf, sizeof(buf));
    fputs(buf, out);
}

/* The Python 3 (3.8 or later) that runs iron_dap.py: its command name
 * into name ("py" means `py -3`), its version into version. On failure,
 * why says what was found instead, if anything. */
static bool debug_find_python(char *name, size_t nsize, char *version, size_t vsize,
                              char *why, size_t wsize) {
#ifdef _WIN32
    const char *const pythons[] = { "python3", "python", "py", NULL };
#else
    const char *const pythons[] = { "python3", "python", NULL };
#endif
    if (wsize) why[0] = '\0';
    for (int i = 0; pythons[i]; i++) {
        char path[4096];
        if (!debug_which(pythons[i], path, sizeof(path))) continue;
#ifdef __APPLE__
        if (debug_is_xcode_shim(path)) {
            snprintf(why, wsize, "%s is the Xcode Command Line Tools placeholder "
                     "(the tools are not installed)", path);
            continue;
        }
#endif
        char v[64];
        char *pargv[] = { path, "-c", "import sys; v = sys.version_info; sys.stdout.write(str(v[0]) + '.' + str(v[1]))", NULL, NULL };
        if (strcmp(pythons[i], "py") == 0) {
            pargv[1] = "-3";
            pargv[2] = "-c";
            pargv[3] = "import sys; v = sys.version_info; sys.stdout.write(str(v[0]) + '.' + str(v[1]))";
        }
        int major = 0, minor = 0;
        if (debug_probe(pargv, v, sizeof(v)) != 0 || sscanf(v, "%d.%d", &major, &minor) != 2) {
            snprintf(why, wsize, "%s does not run", path);
            continue;
        }
        if (major != 3 || minor < 8) {
            snprintf(why, wsize, "%s is Python %d.%d", path, major, minor);
            continue;
        }
        snprintf(name, nsize, "%s", pythons[i]);
        snprintf(version, vsize, "%s", v);
        return true;
    }
    return false;
}

/* The error `iron dap` gives without Python 3, on stderr and, when an
 * editor is on the other end, as the response to its `initialize`
 * request, so the editor shows it instead of "the adapter exited". */
static void dap_report_no_python(const char *why) {
    char msg[2048];
    int n = snprintf(msg, sizeof(msg), "iron dap needs Python 3.8 or later on PATH, and none was found");
    if (why && *why) n += snprintf(msg + n, sizeof(msg) - (size_t)n, " (%s)", why);
    n += snprintf(msg + n, sizeof(msg) - (size_t)n, ".\n");
    char hint[1024];
    debug_install_hint_text("python3", hint, sizeof(hint));
    n += snprintf(msg + n, sizeof(msg) - (size_t)n, "%s", hint);
    snprintf(msg + n, sizeof(msg) - (size_t)n, "Run `iron debug --check` to see what debugging needs.");
    fprintf(stderr, "error: %s\n", msg);
    if (isatty(0)) return;
#ifdef _WIN32
    /* DAP framing counts bytes: no CRLF translation either way. */
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    /* Read the client's first request (initialize) and answer it. */
    int length = -1;
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        if (line[0] == '\r' || line[0] == '\n') { if (length >= 0) break; continue; }
        if (strncmp(line, "Content-Length:", 15) == 0) length = atoi(line + 15);
    }
    if (length <= 0 || length > 1 << 20) return;
    char *body = (char *)malloc((size_t)length + 1);
    if (!body) return;
    size_t got = fread(body, 1, (size_t)length, stdin);
    body[got] = '\0';
    long seq = 0;
    const char *s = strstr(body, "\"seq\"");
    if (s && (s = strchr(s, ':'))) seq = strtol(s + 1, NULL, 10);
    char command[64] = "initialize";
    const char *c = strstr(body, "\"command\"");
    if (c && (c = strchr(c, ':')) && (c = strchr(c, '"'))) {
        size_t k = strcspn(c + 1, "\"");
        if (k < sizeof(command)) snprintf(command, sizeof(command), "%.*s", (int)k, c + 1);
    }
    free(body);
    char esc[4096];
    size_t e = 0;
    for (const char *p = msg; *p && e + 8 < sizeof(esc); p++) {
        if (*p == '"' || *p == '\\') { esc[e++] = '\\'; esc[e++] = *p; }
        else if (*p == '\n') { esc[e++] = '\\'; esc[e++] = 'n'; }
        else if ((unsigned char)*p >= 0x20) esc[e++] = *p;
    }
    esc[e] = '\0';
    char resp[9000];
    int rn = snprintf(resp, sizeof(resp),
        "{\"seq\":1,\"type\":\"response\",\"request_seq\":%ld,\"command\":\"%s\","
        "\"success\":false,\"message\":\"%s\",\"body\":{\"error\":{\"id\":1,"
        "\"format\":\"%s\",\"showUser\":true}}}", seq, command, esc, esc);
    printf("Content-Length: %d\r\n\r\n%s", rn, resp);
    fflush(stdout);
}

/* <iron>/lib/debug/<file> next to the ironc in use, or the source tree's
 * src/debug/<file> in a dev build; NULL when neither exists. */
static char *debug_formatter(const char *ironc, const char *file) {
    char buf[4200];
    const char *slash = strrchr(ironc, '/');
#ifdef _WIN32
    const char *bs = strrchr(ironc, '\\');
    if (bs > slash) slash = bs;
#endif
    if (slash) {
        snprintf(buf, sizeof(buf), "%.*s/../lib/debug/%s", (int)(slash - ironc), ironc, file);
        if (debug_file_exists(buf)) return strdup(buf);
    }
#ifdef IRON_SOURCE_DIR
    snprintf(buf, sizeof(buf), "%s/debug/%s", IRON_SOURCE_DIR, file);
    if (debug_file_exists(buf)) return strdup(buf);
#endif
    return NULL;
}

/* Start gdb or lldb on `binary` with its arguments and the Iron formatters
 * loaded; returns the debugger's exit status. */
static int iron_launch_debugger(const char *ironc, const char *binary,
                                char **args, int nargs) {
#if defined(__APPLE__) || defined(_WIN32)
    const char *first = "lldb", *second = "gdb";
#else
    const char *first = "gdb", *second = "lldb";
#endif
    const char *tool = g_debugger;
    if (!tool) tool = debug_usable(first) ? first : debug_usable(second) ? second : NULL;
    if (!tool || !debug_usable(tool)) {
        if (tool) fprintf(stderr, "error: %s was not found on PATH\n", tool);
        else fprintf(stderr, "error: no debugger found: iron debug starts %s or %s\n", first, second);
        debug_install_hint(stderr, tool ? tool : first);
        fprintf(stderr, "  the binary is built with debug info: %s\n"
                        "  editors can debug it too; see the guide's Debugging section\n", binary);
        return 1;
    }
    char tool_path[4096];
    if (!debug_which(tool, tool_path, sizeof(tool_path))) snprintf(tool_path, sizeof(tool_path), "%s", tool);
    bool lldb = strcmp(tool, "lldb") == 0;
    char *formatter = debug_formatter(ironc, lldb ? "iron_lldb.py" : "iron_gdb.py");
    char cmd[4300] = "";
    if (formatter) {
        snprintf(cmd, sizeof(cmd), lldb ? "command script import %s" : "source %s", formatter);
    } else {
        fprintf(stderr, "note: the Iron value formatters were not found; values show as C\n");
    }
    char **argv = (char **)calloc((size_t)nargs + 16, sizeof(char *));
    if (!argv) { free(formatter); return 1; }
    int ai = 0;
    argv[ai++] = tool_path;
    /* Break on panic: every panic ends in abort(); the formatter script
     * selects the Iron frame that panicked when it stops there. */
    if (lldb) {
        if (formatter) {
            argv[ai++] = "-o"; argv[ai++] = cmd;
            argv[ai++] = "-o"; argv[ai++] = "iron-panic-stop";
        }
        argv[ai++] = "--";
    } else {
        argv[ai++] = "-q";
        if (formatter) { argv[ai++] = "-ex"; argv[ai++] = cmd; }
        argv[ai++] = "-iex"; argv[ai++] = "set breakpoint pending on";
        argv[ai++] = "-ex"; argv[ai++] = "break abort";
        argv[ai++] = "--args";
    }
    argv[ai++] = (char *)binary;
    for (int i = 0; i < nargs; i++) argv[ai++] = args[i];
    argv[ai] = NULL;
    int ret = spawn_and_wait(tool_path, argv);
    free(argv);
    free(formatter);
    return ret;
}

int iron_debug_file(int argc, char **argv) {
    const char *file = NULL;
    char **prog_args = NULL;
    int prog_nargs = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--gdb") == 0) g_debugger = "gdb";
        else if (strcmp(argv[i], "--lldb") == 0) g_debugger = "lldb";
        else if (strcmp(argv[i], "--") == 0) {
            prog_args = &argv[i + 1];
            prog_nargs = argc - i - 1;
            break;
        } else if (!file) file = argv[i];
        else { fprintf(stderr, "error: unexpected argument '%s'\n", argv[i]); return 1; }
    }
    if (!file) { fprintf(stderr, "error: iron debug needs a .iron file or an iron.toml\n"); return 1; }
    char out[4200];
    const char *base = strrchr(file, '/');
#ifdef _WIN32
    const char *bs = strrchr(file, '\\');
    if (bs > base) base = bs;
#endif
    base = base ? base + 1 : file;
#ifdef _WIN32
    const char *tmp = getenv("TEMP");
    snprintf(out, sizeof(out), "%s\\%.*s-debug.exe", tmp ? tmp : ".",
             (int)(strlen(base) - 5), base);
#else
    const char *tmp = getenv("TMPDIR");
    snprintf(out, sizeof(out), "%s/%.*s-debug-%d", tmp && *tmp ? tmp : "/tmp",
             (int)(strlen(base) - 5), base, (int)getpid());
#endif
    char *ironc = find_ironc();
    char *build_argv[] = { ironc, "build", (char *)file, "--debug", "-o", out, NULL };
    int ret = spawn_and_wait(ironc, build_argv);
    if (ret == 0) ret = iron_launch_debugger(ironc, out, prog_args, prog_nargs);
    remove(out);
    free(ironc);
    return ret;
}

/* `iron dap [--adapter <path>]`: the Debug Adapter Protocol server that
 * editors run (lib/debug/iron_dap.py, in Python): it builds .iron files
 * and packages with --debug, runs lldb-dap or gdb's DAP mode with the
 * value formatters loaded, and shows locals under their Iron names. */
int iron_dap(const char *self_path, int argc, char **argv) {
    char *ironc = find_ironc();
    char *script = debug_formatter(ironc, "iron_dap.py");
    free(ironc);
    if (!script) {
        fprintf(stderr, "error: iron dap: lib/debug/iron_dap.py was not found next to this iron\n");
        return 1;
    }
    char python[32], version[64], why[4200];
    if (!debug_find_python(python, sizeof(python), version, sizeof(version), why, sizeof(why))) {
        dap_report_no_python(why);
        free(script);
        return 1;
    }
    char **dargv = (char **)calloc((size_t)argc + 6, sizeof(char *));
    if (!dargv) { free(script); return 1; }
    int ai = 0;
    dargv[ai++] = (char *)python;
    if (strcmp(python, "py") == 0) dargv[ai++] = "-3";
    dargv[ai++] = script;
    dargv[ai++] = "--iron";
    dargv[ai++] = (char *)self_path;
    for (int i = 2; i < argc; i++) dargv[ai++] = argv[i];
    dargv[ai] = NULL;
    int ret = spawn_and_wait(python, dargv);
    free(dargv);
    free(script);
    return ret;
}

/* One line of `iron debug --check`: "  ok   what" or "  --   what". */
static void check_line(bool ok, const char *fmt, const char *a, const char *b) {
    printf("  %s  ", ok ? "ok " : "-- ");
    printf(fmt, a, b);
    printf("\n");
}

/* `iron debug --check` (also `iron dap --check`): what `iron debug` and
 * `iron dap` need, what is found, and how to get what is missing.
 * Exits 0 when both can debug, 1 otherwise. */
int iron_debug_check(const char *self_path) {
#if defined(__APPLE__) || defined(_WIN32)
    const char *const tools[] = { "lldb", "gdb", NULL };
#else
    const char *const tools[] = { "gdb", "lldb", NULL };
#endif
    printf("iron debug (a debugger in the terminal):\n");
    const char *debugger = NULL;
    for (int i = 0; tools[i]; i++) {
        char path[4096], v[256];
        if (!debug_usable(tools[i])) {
            check_line(false, "%s: not found%s", tools[i], "");
            continue;
        }
        debug_which(tools[i], path, sizeof(path));
        char *vargv[] = { path, "--version", NULL };
        debug_probe(vargv, v, sizeof(v));
        check_line(true, "%s (%s)", v[0] ? v : tools[i], path);
        if (!debugger) debugger = tools[i];
    }
    if (!debugger) debug_install_hint(stdout, tools[0]);

    printf("iron dap (the debug adapter VS Code, Neovim and Zed run):\n");
    bool dap_ok = false;
    char python[32], version[64], why[4200];
    char *ironc = find_ironc();
    char *script = debug_formatter(ironc, "iron_dap.py");
    if (!debug_find_python(python, sizeof(python), version, sizeof(version), why, sizeof(why))) {
        check_line(false, "Python 3.8 or later: not found%s%s", why[0] ? "; " : "", why);
        debug_install_hint(stdout, "python3");
    } else {
        check_line(true, "Python %s (%s)", version, python);
        if (!script) {
            check_line(false, "lib/debug/iron_dap.py: not found next to %s%s", ironc, "");
        } else {
            /* The adapter finds its debugger itself (lldb-dap, else gdb
             * 14+, or IRON_DAP_ADAPTER): ask it. */
            char *cargv[] = { python, NULL, NULL, NULL, NULL, NULL };
            int ai = 1;
            if (strcmp(python, "py") == 0) cargv[ai++] = "-3";
            cargv[ai++] = script;
            cargv[ai++] = "--check";
            fflush(stdout);
            dap_ok = spawn_and_wait(python, cargv) == 0;
        }
    }

    printf("value formatters (Iron values in the debugger):\n");
    char *lldb_fmt = debug_formatter(ironc, "iron_lldb.py");
    char *gdb_fmt = debug_formatter(ironc, "iron_gdb.py");
    check_line(lldb_fmt != NULL, "%s%s", lldb_fmt ? lldb_fmt : "iron_lldb.py: not found",
               lldb_fmt ? "" : " (values show as C in LLDB)");
    check_line(gdb_fmt != NULL, "%s%s", gdb_fmt ? gdb_fmt : "iron_gdb.py: not found",
               gdb_fmt ? "" : " (values show as C in gdb)");
    free(lldb_fmt);
    free(gdb_fmt);
    free(script);
    free(ironc);
    (void)self_path;

    printf("\n");
    if (debugger) printf("iron debug: ready (%s)\n", debugger);
    else printf("iron debug: not ready, no debugger\n");
    printf("iron dap: %s\n", dap_ok ? "ready" : "not ready, see above");
#ifdef _WIN32
    /* What VS Code's Iron extension does here (iron.debug.windowsDebugger
     * set to auto, the default): iron dap when it is ready, else the C/C++
     * extension's Visual Studio debugger (cppvsdbg). */
    if (dap_ok)
        printf("VS Code: the Iron extension debugs through iron dap\n");
    else
        printf("VS Code: the Iron extension falls back to the C/C++ extension's debugger "
               "(ms-vscode.cpptools), without Iron names, panic stops or Iron expressions\n");
#endif
    return debugger && dap_ok ? 0 : 1;
}

/* Whether the C is compiled without optimization: --dev or --no-dev, the
 * last one given, else `dev` in [build] of iron.toml, which a release or
 * debug build does not take. */
static bool dev_build(const IronProject *proj, int argc, char **argv) {
    int flag = -1;
    bool other = false;
    for (int i = 2; i < argc && strcmp(argv[i], "--") != 0; i++) {
        if (strcmp(argv[i], "--dev") == 0) flag = 1;
        else if (strcmp(argv[i], "--no-dev") == 0) flag = 0;
        else if (strcmp(argv[i], "--release") == 0 || strcmp(argv[i], "--debug") == 0) other = true;
    }
    if (flag >= 0) return flag == 1;
    return !other && proj->dev && strcmp(proj->dev, "on") == 0;
}

static int cmd_build(bool run_after, int argc, char **argv) {
    bool colors = iron_color_init();

    /* Parse --verbose, --release, and -- separator for passthrough args.
     * Phase 94 LIB-04: --release is parsed at the iron build CLI layer and
     * forwarded to ironc below; the Finished status line differentiates
     * "release [optimized]" from "dev [unoptimized]" based on the same flag. */
    /* The flags `iron build --help` and `iron run --help` list (manual
     * 10.4); the ones iron does not act on itself go to ironc as given. */
    static const char *const allowed_build[] = {
        "--verbose", "--release", "--dev", "--no-dev", "--debug", "--target-cpu=", "--target-cpu", "--simd=", "--simd", "--target=", "--target", "-o", "--output",
        "--debug-build", "--emit-c", "--test", "--no-optimize", "--strict-v3", "--no-strict-v3",
        "--force-comptime", "--dump-ir-passes", "--report-compression",
        "--report-bounds-checks", "--warn-fusion-break",
        "--elide-checks", "--no-elide-checks", "--warnings-as-errors", "--no-warnings-as-errors", "--check-overflow", "--no-check-overflow", "--report-elided",
        "--borrow-check", "--borrow-check=", "--no-borrow-check", "--no-borrow-cache", "--no-cache", "--borrow-base=",
        "--borrow-base", "--no-c-cache", "--offline", "--ml-backend=", "--ml-backend",
        "--borrow-audit", "--format", "--format=", "--build-manifest", "--build-manifest=", "--build-manifest-value=",
        "--build-manifest-value", "--check-build-manifest=", "--check-build-manifest", NULL };
    static const char *const allowed_run[] = {
        "--verbose", "--release", "--dev", "--no-dev", "--debug", "--target-cpu=", "--target-cpu", "--simd=", "--simd", "--target=", "--target", "-o", "--output",
        "--debug-build", "--no-optimize", "--strict-v3", "--no-strict-v3",
        "--force-comptime", "--dump-ir-passes", "--report-compression",
        "--report-bounds-checks", "--warn-fusion-break",
        "--elide-checks", "--no-elide-checks", "--warnings-as-errors", "--no-warnings-as-errors", "--check-overflow", "--no-check-overflow", "--report-elided",
        "--borrow-check", "--borrow-check=", "--no-borrow-check", "--no-borrow-cache", "--no-cache", "--no-c-cache",
        "--offline", "--ml-backend=", "--ml-backend", "--borrow-audit", NULL };
    static const char *const allowed_debug[] = { "--verbose", "--gdb", "--lldb", NULL };
    if (reject_unknown_args(g_debug_session ? "debug" : run_after ? "run" : "build", argc, argv,
                            g_debug_session ? allowed_debug : run_after ? allowed_run : allowed_build,
                            0) != 0)
        return 1;
    bool verbose = false;
    bool release = false;
    bool debug = g_debug_session; /* --debug: debug info on Iron lines (#312) */
    const char *target = NULL;   /* --target=<name>: web or a cross target, forwarded to ironc */
    const char *target_cpu = NULL;
    const char *simd_mode = NULL;
    const char *output_override = NULL;   /* -o / --output */
    const char *passthrough[16];
    int passthrough_count = 0;
    bool manifest_check = false;   /* --check-build-manifest: nothing is built */
    char **run_args = NULL;
    int run_arg_count = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) {
            output_override = argv[++i];
        } else if (strcmp(argv[i], "--target-cpu") == 0 || strncmp(argv[i], "--target-cpu=", 13) == 0) {
            target_cpu = argv[i][12] == '=' ? argv[i] + 13 : argv[++i];
        } else if (strcmp(argv[i], "--simd") == 0 || strncmp(argv[i], "--simd=", 7) == 0) {
            simd_mode = argv[i][6] == '=' ? argv[i] + 7 : argv[++i];
        } else if (strcmp(argv[i], "--target") == 0) {
            target = argv[++i];
            if (strcmp(target, "native") == 0) target = NULL;
        } else if (strcmp(argv[i], "--borrow-base") == 0) {
            i++;   /* add_borrow_args reads it */
        } else if (strcmp(argv[i], "--ml-backend") == 0 || strncmp(argv[i], "--ml-backend=", 13) == 0) {
            /* cmd_project put it in IRON_ML_BACKEND for ironc */
            if (argv[i][12] == '\0') i++;
        } else if (is_manifest_flag(argv[i])) {
            /* any number of them: forwarded below, not in passthrough */
            if (strcmp(argv[i], "--build-manifest-value") == 0 ||
                strcmp(argv[i], "--check-build-manifest") == 0) {
                fprintf(stderr, "error: %s takes a value: %s=%s\n", argv[i], argv[i],
                        argv[i][2] == 'b' ? "NAME=VALUE" : "FILE");
                return 1;
            }
            if (strncmp(argv[i], "--check-", 8) == 0) manifest_check = true;
        } else if (argv[i][0] == '-' && argv[i][1] == '-' && strcmp(argv[i], "--") != 0 &&
                   strcmp(argv[i], "--verbose") != 0 && strcmp(argv[i], "--release") != 0 &&
                   strcmp(argv[i], "--dev") != 0 && strcmp(argv[i], "--no-dev") != 0 &&
                   strcmp(argv[i], "--debug") != 0 && strcmp(argv[i], "--gdb") != 0 &&
                   strcmp(argv[i], "--lldb") != 0 && strncmp(argv[i], "--target=", 9) != 0 &&
                   strncmp(argv[i], "--borrow-base=", 14) != 0) {
            if (passthrough_count < (int)(sizeof(passthrough) / sizeof(passthrough[0])))
                passthrough[passthrough_count++] = argv[i];
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--release") == 0) {
            release = true;
        } else if (strcmp(argv[i], "--debug") == 0) {
            debug = true;
        } else if (strcmp(argv[i], "--gdb") == 0) {
            g_debugger = "gdb";
        } else if (strcmp(argv[i], "--lldb") == 0) {
            g_debugger = "lldb";
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
            if (strcmp(target, "native") == 0) target = NULL;
        } else if (strcmp(argv[i], "--") == 0) {
            run_args = &argv[i + 1];
            run_arg_count = argc - i - 1;
            break;
        }
    }

    /* The target names a directory under target/: check it before any
     * directory is made (`--target=../x` made one outside the package). */
    if (target && iron_target_is_host(target)) target = NULL;
    if (target && strcmp(target, "web") != 0 && !iron_target_lookup(target)) {
        fprintf(stderr, "error: unknown target '%s'. valid targets: native, web, %s\n",
                target, iron_target_names());
        return 1;
    }

    /* 1. Find iron.toml */
    char *toml_path = find_iron_toml();
    if (!toml_path) {
        iron_print_error(colors, "no iron.toml found in current directory or any parent");
        fprintf(stderr, "hint: run 'iron init' to create a new project, or pass a .iron file\n");
        return 1;
    }

    /* 2. Parse iron.toml */
    IronProject *proj = iron_toml_parse(toml_path);
    if (proj && proj->error) {
        manifest_usable(proj, colors);
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }
    if (!proj || !proj->name || !proj->version) {
        iron_print_error(colors, "invalid iron.toml: missing required fields (name, version)");
        free(toml_path);
        if (proj) iron_toml_free(proj);
        return 1;
    }
    if (!manifest_usable(proj, colors)) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    /* Phase 94 LIB-06: reject `iron run` on type=lib at iron.toml-parse moment.
     * This fires BEFORE entry-file lookup or any compile work so the user
     * gets the friendly hint immediately. The em-dash in the locked CONTEXT
     * message is intentional (per 94-CONTEXT.md verbatim). */
    if (run_after && proj->type && strcmp(proj->type, "lib") == 0) {
        char msg[1024];
        snprintf(msg, sizeof(msg),
                 "package '%s' has type \"lib\" \xe2\x80\x94 libraries are not directly runnable.",
                 proj->name);
        iron_print_error(colors, msg);
        fprintf(stderr,
                "  hint: run `iron build` to produce target/lib%s.a, or vendor the\n"
                "        library into a binary project's vendor/ directory.\n",
                proj->name);
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    /* Iron has no package manager: stop on a legacy [dependencies] entry
     * before any filesystem work so the migration hint is the only output. */
    if (check_legacy_dependencies(proj, colors) != 0) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    /* Phase 95 PIN-02 / PIN-03: enforce iron-compiler version pinning.
     * Fires after iron.toml parse + LIB-06 rejection but before any
     * filesystem work (target/ creation, ironc spawn) so a mismatched
     * constraint is fail-fast and side-effect-free. cmd_run dispatches
     * through cmd_build(true, ...) (see cmd_project), so this single
     * call site covers both `iron build` and `iron run`. */
    if (check_iron_version(proj, colors, false) != 0) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    /* 3. Derive project directory and entry point */
    char *proj_dir = get_project_dir(toml_path);
    const char *entry_basename = (proj->type && strcmp(proj->type, "lib") == 0)
                                  ? "src/lib.iron" : "src/main.iron";
    char entry_path[4096];
    snprintf(entry_path, sizeof(entry_path), "%s/%s", proj_dir, entry_basename);

    /* Verify entry file exists */
    struct stat st;
    if (stat(entry_path, &st) != 0) {
        char msg[512];
        snprintf(msg, sizeof(msg), "entry point not found: %s", entry_basename);
        iron_print_error(colors, msg);
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }

    /* 4. Ensure target/ directory exists */
    char target_dir[4096];
    snprintf(target_dir, sizeof(target_dir), "%s/target", proj_dir);
#ifdef _WIN32
    _mkdir(target_dir);
#else
    if (mkdir(target_dir, 0755) != 0 && errno != EEXIST) {
        char msg[512];
        snprintf(msg, sizeof(msg), "cannot create target/: %s", strerror(errno));
        iron_print_error(colors, msg);
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }
#endif

    /* 5. Build output path: target/<name> for bin, target/lib<name>.a for lib.
     * Phase 94 LIB-01: type=lib routes through the archive emit path. The
     * --emit-archive flag is forwarded to ironc below so the static archive
     * pipeline runs (clang -c then llvm-ar/ar wrap).
     *
     * Phase 96 RUN-02: when running a bin package (run_after && !is_lib),
     * route the binary to <proj_dir>/target/run/<name> instead of
     * <proj_dir>/target/<name> so cwd and the package root stay clean. mkdir
     * target/run/ if needed; ignore EEXIST. The lib branch is unaffected
     * (libs still emit to target/lib<name>.a; Phase 94 LIB-06 already rejects
     * `iron run` on libs upstream). `iron build` (run_after=false) keeps the
     * v3.1 behavior: binaries land at target/<name> so external scripts that
     * look for build artifacts there continue to work. */
    bool is_lib = (proj->type && strcmp(proj->type, "lib") == 0);
    bool route_to_run_dir = run_after && !is_lib;
    /* A cross target's binary cannot run here, and it lands in its own
     * directory so builds for several targets do not overwrite each other. */
    bool cross = target && strcmp(target, "web") != 0;
    if (cross && run_after) {
        char msg[256];
        snprintf(msg, sizeof(msg), "a %s binary cannot run on this host; use `iron build --target=%s`", target, target);
        iron_print_error(colors, msg);
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }
    if (cross && is_lib) {
        iron_print_error(colors, "library packages cannot be built for another target yet");
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }
#ifdef _WIN32
    /* ironc has no archive path on Windows (invoke_clang_compile_only): it
     * would link the library as a program, which has no main. */
    if (is_lib) {
        iron_print_error(colors, "library packages cannot be built on Windows yet");
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }
#endif
    if (cross) {
        char target_sub[4096];
        snprintf(target_sub, sizeof(target_sub), "%s/target/%s", proj_dir, target);
#ifdef _WIN32
        _mkdir(target_sub);
#else
        if (mkdir(target_sub, 0755) != 0 && errno != EEXIST) {
            char msg[512];
            snprintf(msg, sizeof(msg), "cannot create target/%s/: %s", target, strerror(errno));
            iron_print_error(colors, msg);
            free(proj_dir); free(toml_path); iron_toml_free(proj);
            return 1;
        }
#endif
    }
    if (route_to_run_dir) {
        char target_run_dir[4096];
        snprintf(target_run_dir, sizeof(target_run_dir),
                 "%s/target/run", proj_dir);
#ifdef _WIN32
        _mkdir(target_run_dir);
#else
        if (mkdir(target_run_dir, 0755) != 0 && errno != EEXIST) {
            char msg[512];
            snprintf(msg, sizeof(msg),
                     "cannot create target/run/: %s", strerror(errno));
            iron_print_error(colors, msg);
            free(proj_dir); free(toml_path); iron_toml_free(proj);
            return 1;
        }
#endif
    }
    char output_path[4096];
#ifdef _WIN32
    if (is_lib) {
        snprintf(output_path, sizeof(output_path),
                 "%s/target/lib%s.a", proj_dir, proj->name);
    } else if (route_to_run_dir) {
        snprintf(output_path, sizeof(output_path),
                 "%s/target/run/%s.exe", proj_dir, proj->name);
    } else {
        snprintf(output_path, sizeof(output_path),
                 "%s/target/%s.exe", proj_dir, proj->name);
    }
#else
    if (is_lib) {
        snprintf(output_path, sizeof(output_path),
                 "%s/target/lib%s.a", proj_dir, proj->name);
    } else if (route_to_run_dir) {
        snprintf(output_path, sizeof(output_path),
                 "%s/target/run/%s", proj_dir, proj->name);
    } else {
        snprintf(output_path, sizeof(output_path),
                 "%s/target/%s", proj_dir, proj->name);
    }
#endif
    if (cross) {
        /* target/<target>/<name>, with the target's executable suffix. */
        snprintf(output_path, sizeof(output_path), "%s/target/%s/%s%s", proj_dir, target, proj->name,
                 strncmp(target, "windows-", 8) == 0 ? ".exe" : "");
    }
    if (output_override) snprintf(output_path, sizeof(output_path), "%s", output_override);

    /* 6. Assemble sources: vendored files + project files, or just the
     * entry point for a single-file project with nothing vendored. */
    char build_source[4096];
    if (assemble_sources(proj, proj_dir, entry_path, colors,
                         build_source, sizeof(build_source)) != 0) {
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }

    /* 7. Assemble the ironc argv:
     *    ironc build <source> --output <output_path> [flags] */
    char *ironc = find_ironc();
    PathList args = {0};
    path_list_add(&args, ironc);
    path_list_add(&args, "build");
    path_list_add(&args, build_source);
    path_list_add(&args, "--output");
    path_list_add(&args, output_path);
    path_list_add(&args, "--package-root");
    path_list_add(&args, proj_dir);
    /* A packed source: its file markers are iron's, and are honored. */
    if (strcmp(build_source, entry_path) != 0) path_list_add(&args, "--packed-source");
    if (verbose) path_list_add(&args, "--verbose");
    /* Phase 94 LIB-04: forward --release from iron build CLI to ironc so
     * native -O2 (and web -Oz -flto) optimization tiers reach the underlying
     * clang -c invocation. Applies to both type=bin and type=lib builds. */
    if (release) path_list_add(&args, "--release");
    if (dev_build(proj, argc, argv)) path_list_add(&args, "--dev");
    if (debug) path_list_add(&args, "--debug");
    if (!target_cpu) target_cpu = proj->target_cpu;
    if (!simd_mode) simd_mode = proj->simd;
    if (target_cpu) {
        path_list_add(&args, "--target-cpu");
        path_list_add(&args, target_cpu);
    }
    if (simd_mode) {
        path_list_add(&args, "--simd");
        path_list_add(&args, simd_mode);
    }
    if (!add_borrow_args(proj, proj_dir, argc, argv, false, true, false, &args, colors)) {
        path_list_free(&args);
        free(ironc); free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }
    for (int i = 0; i < passthrough_count; i++) path_list_add(&args, passthrough[i]);
    /* Keep link arguments in user order and let ironc enforce its limit. */
    for (int i = 2; i < argc && strcmp(argv[i], "--") != 0; i++) {
        if (option_takes_value(argv[i])) i++;
        else if (is_link_flag(argv[i]) || is_manifest_flag(argv[i])) path_list_add(&args, argv[i]);
    }
    if (target) {
        char tflag[160];
        snprintf(tflag, sizeof(tflag), "--target=%s", target);
        path_list_add(&args, tflag);
    }
    /* Phase 94 LIB-01: lib builds go through ironc's archive emit path. */
    if (is_lib) {
        path_list_add(&args, "--emit-archive");
        path_list_add(&args, "--pkg-name");
        path_list_add(&args, proj->name);
        path_list_add(&args, "--pkg-version");
        path_list_add(&args, proj->version);
    }
    char **spawn_argv = (char **)malloc(sizeof(char *) * (size_t)(args.count + 1));
    if (!spawn_argv) {
        fprintf(stderr, "error: out of memory\n");
        path_list_free(&args);
        free(ironc); free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }
    for (int i = 0; i < args.count; i++) spawn_argv[i] = args.items[i];
    spawn_argv[args.count] = NULL;

    /* 8. Print compiling status */
    char detail[512];
    snprintf(detail, sizeof(detail), "%s v%s", proj->name, proj->version);
    iron_print_status(colors, manifest_check ? "Checking" : "Compiling", detail);

    /* 9. Time the build and invoke ironc */
    double t_start = get_time_sec();
    int ret = spawn_and_wait(ironc, spawn_argv);
    double elapsed = get_time_sec() - t_start;
    {
        char combined_final[4200];
        snprintf(combined_final, sizeof(combined_final), "%s/target/combined.iron", proj_dir);
        if (strcmp(build_source, entry_path) != 0) unpublish_generated(build_source, combined_final);
    }

    free(spawn_argv);
    path_list_free(&args);

    /* 10. Report result.
     * Phase 94 LIB-04: status line differentiates "release [optimized]" from
     * "dev [unoptimized]" based on whether --release was passed to iron build. */
    if (ret == 0 && !manifest_check) {
        snprintf(detail, sizeof(detail), "%s [%s] in %.2fs",
                 release ? "release" : "dev",
                 release ? "optimized" : "unoptimized",
                 elapsed);
        iron_print_status(colors, "Finished", detail);

        if (g_debug_session) {
            iron_print_status(colors, "Debugging", output_path);
            ret = iron_launch_debugger(ironc, output_path, run_args, run_arg_count);
        } else if (run_after) {
            iron_print_status(colors, "Running", output_path);

            /* Execute the built binary with passthrough args */
            int exec_argc = 1 + run_arg_count + 1;
            char **exec_argv = (char **)malloc(sizeof(char *) * (size_t)exec_argc);
            if (!exec_argv) {
                fprintf(stderr, "error: out of memory\n");
                free(ironc); free(proj_dir); free(toml_path); iron_toml_free(proj);
                return 1;
            }
            exec_argv[0] = output_path;
            for (int i = 0; i < run_arg_count; i++) {
                exec_argv[1 + i] = run_args[i];
            }
            exec_argv[1 + run_arg_count] = NULL;

            ret = spawn_and_wait(output_path, exec_argv);
            free(exec_argv);
        }
    }
    /* ironc errors already printed to stderr — pass through unchanged */

    free(ironc);
    free(proj_dir);
    free(toml_path);
    iron_toml_free(proj);
    return ret;
}

/* ── cmd_check ──────────────────────────────────────────────────────────── */

static int cmd_check(int argc, char **argv) {
    static const char *const allowed[] = {
        "--borrow-check", "--borrow-check=", "--no-borrow-check", "--no-borrow-cache", "--no-cache",
        "--report-borrow", "--report-borrow=", "--borrow-entry", "--borrow-entry=", "--format", "--format=", "--why", "--why=",
        "--why-summary", "--why-summary=", "--emit-witness", "--emit-witness=", "--update-contracts",
        "--report-allocs", "--report-allocs=", "--report-panics", "--report-panics=",
        "--report-caps", "--report-caps=", "--extern-header", "--extern-header=", "--update-ratchet", "--borrow-base=", "--borrow-base",
        "--warnings-as-errors", "--no-warnings-as-errors", NULL };
    if (reject_unknown_args("check", argc, argv, allowed, 0) != 0) return 1;
    for (int i = 2; i < argc; i++)
        if (strcmp(argv[i], "--extern-header") == 0 || strcmp(argv[i], "--extern-header=") == 0) {
            fprintf(stderr, "error: --extern-header takes a file: --extern-header=FILE\n");
            return 1;
        }
    for (int i = 2; i < argc; i++)
        if (strcmp(argv[i], "--borrow-entry") == 0) {
            fprintf(stderr, "error: --borrow-entry takes a function: --borrow-entry=main\n");
            return 1;
        }
    for (int i = 2; i < argc; i++)
        if (strcmp(argv[i], "--why") == 0 || strcmp(argv[i], "--why-summary") == 0) {
            fprintf(stderr, "error: %s takes a value: %s=%s\n", argv[i], argv[i],
                    argv[i][5] ? "<func>" : "<file>:<line>[:<col>]");
            return 1;
        }
    bool colors = iron_color_init();

    char *toml_path = find_iron_toml();
    if (!toml_path) {
        iron_print_error(colors, "no iron.toml found");
        return 1;
    }

    IronProject *proj = iron_toml_parse(toml_path);
    if (!proj || (!proj->name && !proj->error)) {
        iron_print_error(colors, "invalid iron.toml: missing required field (name)");
        free(toml_path);
        if (proj) iron_toml_free(proj);
        return 1;
    }
    if (!manifest_usable(proj, colors)) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    if (check_legacy_dependencies(proj, colors) != 0) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    /* Report a version pin mismatch as a warning (malformed pins still
     * fail). */
    if (check_iron_version(proj, colors, true) != 0) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }

    char *proj_dir = get_project_dir(toml_path);
    const char *entry_basename = (proj->type && strcmp(proj->type, "lib") == 0)
                                  ? "src/lib.iron" : "src/main.iron";
    char entry_path[4096];
    snprintf(entry_path, sizeof(entry_path), "%s/%s", proj_dir, entry_basename);

    /* Check the same source set `iron build` compiles, so vendored code and
     * sibling src/ files resolve. */
    char check_source[4096];
    if (assemble_sources(proj, proj_dir, entry_path, colors,
                         check_source, sizeof(check_source)) != 0) {
        free(proj_dir); free(toml_path); iron_toml_free(proj);
        return 1;
    }

    char detail[512];
    snprintf(detail, sizeof(detail), "%s v%s", proj->name, proj->version ? proj->version : "?");
    iron_print_status(colors, "Checking", detail);

    char *ironc = find_ironc();
    /* A packed source: its file markers are iron's, and are honored. */
    bool check_packed = strcmp(check_source, entry_path) != 0;
    PathList borrow_args = {0};
    int ret = 1;
    if (add_borrow_args(proj, proj_dir, argc, argv, true, true, true, &borrow_args, colors)) {
        char *spawn_argv[8 + 80];
        int n = 0;
        spawn_argv[n++] = ironc;
        spawn_argv[n++] = "check";
        spawn_argv[n++] = check_source;
        spawn_argv[n++] = "--package-root";
        spawn_argv[n++] = proj_dir;
        if (check_packed) spawn_argv[n++] = "--packed-source";
        for (int i = 0; i < borrow_args.count && n < 8 + 79; i++) spawn_argv[n++] = borrow_args.items[i];
        spawn_argv[n] = NULL;
        ret = spawn_and_wait(ironc, spawn_argv);
    }
    path_list_free(&borrow_args);
    {
        char combined_final[4200];
        snprintf(combined_final, sizeof(combined_final), "%s/target/combined.iron", proj_dir);
        if (strcmp(check_source, entry_path) != 0) unpublish_generated(check_source, combined_final);
    }

    if (ret == 0) {
        iron_print_status(colors, "Finished", "check completed");
    }

    free(ironc);
    free(proj_dir);
    free(toml_path);
    iron_toml_free(proj);
    return ret;
}

/* ── cmd_test ───────────────────────────────────────────────────────────── */

/* Whether the file declares `func main(` at the start of a line: a
 * standalone test program, rather than a file of `test` blocks. */
static bool defines_main(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char line[4096];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        const char *c = line;
        while (*c == ' ' || *c == '\t' || (unsigned char)*c == 0xEF ||
               (unsigned char)*c == 0xBB || (unsigned char)*c == 0xBF) c++;
        if (strncmp(c, "pub ", 4) == 0) c += 4;
        if (strncmp(c, "func main(", 10) == 0) found = true;
    }
    fclose(f);
    return found;
}

/*
 * `iron test [filter]`: the `test "name" { ... }` blocks of vendor/, src/
 * and tests/ are compiled together, as one program with the project's own
 * code (target/tests.iron), and run by `ironc test`, one process per test;
 * the filter keeps the tests whose name contains it. A tests/test_*.iron
 * file with its own main is a standalone test program, run as before.
 */
static int cmd_test(int argc, char **argv) {
    static const char *const allowed[] = {
        "--borrow-check", "--borrow-check=", "--no-borrow-check", "--no-borrow-cache", "--no-cache", "--no-c-cache",
        "--dev", "--no-dev", "--elide-checks", "--no-elide-checks", "--warnings-as-errors", "--no-warnings-as-errors", "--check-overflow", "--no-check-overflow", 
        "--borrow-base=", "--offline", "--ml-backend=", "--ml-backend",
        "--fuzz", "--fuzz=", "--replay", "--replay=", "--format", "--format=", "--allocations", "--allocations=", NULL };
    if (reject_unknown_args("test", argc, argv, allowed, 1) != 0) return 1;
    bool colors = iron_color_init();
    /* `iron test [filter]`, or `iron test -- <filter>` for a filter that
     * starts with '-'. */
    const char *filter = NULL, *fuzz = NULL, *replay = NULL, *allocations = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            if (i + 1 < argc && !filter) filter = argv[i + 1];
            if (i + 2 < argc) {
                fprintf(stderr, "error: unexpected argument '%s' for 'iron test'\n", argv[i + 2]);
                return 1;
            }
            break;
        }
        if (strcmp(argv[i], "--ml-backend") == 0) { i++; continue; }
        if (strcmp(argv[i], "--fuzz") == 0) { fuzz = argv[++i]; continue; }
        if (strcmp(argv[i], "--replay") == 0) { replay = argv[++i]; continue; }
        if (strncmp(argv[i], "--fuzz=", 7) == 0) fuzz = argv[i] + 7;
        if (strncmp(argv[i], "--replay=", 9) == 0) replay = argv[i] + 9;
        if (strcmp(argv[i], "--allocations") == 0 || strncmp(argv[i], "--allocations=", 14) == 0) allocations = argv[i];
        if ((argv[i][0] != '-' || argv[i][1] == '\0') && !filter) filter = argv[i];
    }

    char *toml_path = find_iron_toml();
    if (!toml_path) {
        iron_print_error(colors, "no iron.toml found");
        return 1;
    }
    IronProject *proj = iron_toml_parse(toml_path);
    if (!proj || (!proj->name && !proj->error)) {
        iron_print_error(colors, "invalid iron.toml: missing required field (name)");
        free(toml_path);
        if (proj) iron_toml_free(proj);
        return 1;
    }
    if (!manifest_usable(proj, colors)) {
        free(toml_path);
        iron_toml_free(proj);
        return 1;
    }
    char *proj_dir = get_project_dir(toml_path);

    char detail[512];
    snprintf(detail, sizeof(detail), "%s v%s", proj->name, proj->version ? proj->version : "?");
    iron_print_status(colors, "Testing", detail);

    PathList vendor_files = {0}, project_files = {0}, test_files = {0};
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s/vendor", proj_dir);
    if (is_dir(dir)) collect_vendor_dir(dir, &vendor_files);
    collect_project_sources(proj_dir, &project_files);
    snprintf(dir, sizeof(dir), "%s/tests", proj_dir);
    bool has_tests_dir = is_dir(dir);
    bool has_standalone = false;
    if (has_tests_dir) {
        PathList names = {0};
        if (list_dir_sorted(dir, &names) == 0) {
            for (int i = 0; i < names.count; i++) {
                if (!has_iron_ext(names.items[i])) continue;
                char path[4096];
                snprintf(path, sizeof(path), "%s/%s", dir, names.items[i]);
                if (!is_file(path)) continue;
                if (defines_main(path)) {
                    if (strncmp(names.items[i], "test_", 5) == 0) has_standalone = true;
                } else {
                    path_list_add(&test_files, path);
                }
            }
        }
        path_list_free(&names);
    }

    /* target/tests.iron: the project with its test files. */
    char target_dir[4096], combined_path[4096];
    snprintf(target_dir, sizeof(target_dir), "%s/target", proj_dir);
#ifdef _WIN32
    _mkdir(target_dir);
#else
    mkdir(target_dir, 0755);
#endif
    char tests_final[4096], tmp_path[4200];
    snprintf(tests_final, sizeof(tests_final), "%s/target/tests.iron", proj_dir);
    size_t proj_prefix = strlen(proj_dir) + 1;
    PathList *groups[3] = { &vendor_files, &project_files, &test_files };
    int ret = 0;
    for (int g = 0; g < 3 && ret == 0; g++)
        for (int i = 0; i < groups[g]->count && ret == 0; i++)
            if (!check_marker_path(groups[g]->items[i] + proj_prefix, colors)) ret = 1;
    FILE *combined = ret ? NULL : open_generated(tests_final, tmp_path, sizeof(tmp_path));
    if (!combined) {
        if (!ret) iron_print_error(colors, "cannot create target/tests.iron");
        ret = 1;
    } else {
        for (int g = 0; g < 3 && ret == 0; g++) {
            for (int i = 0; i < groups[g]->count && ret == 0; i++) {
                if (append_marked_file(combined, groups[g]->items[i] + proj_prefix,
                                       groups[g]->items[i]) != 0) {
                    char msg[4300];
                    snprintf(msg, sizeof(msg), "cannot read %s: %s",
                             groups[g]->items[i] + proj_prefix, strerror(errno));
                    iron_print_error(colors, msg);
                    ret = 1;
                }
            }
        }
        if (fclose(combined) != 0 && ret == 0) ret = 1;
        if (ret == 0 && !publish_generated(tmp_path, tests_final, combined_path,
                                           sizeof(combined_path))) {
            iron_print_error(colors, "cannot create target/tests.iron");
            ret = 1;
        }
        if (ret != 0) remove(tmp_path);
    }
    if (ret == 0) {
        char *ironc = find_ironc();
        PathList borrow_args = {0};
        if (!add_borrow_args(proj, proj_dir, argc, argv, true, false, false, &borrow_args, colors)) {
            ret = 1;
        } else {
            /* Both test runners get the package policy, including every
             * vendor override. Only the combined input has file markers. */
            char **args = calloc((size_t)borrow_args.count + 14, sizeof(*args));
            if (!args) {
                iron_print_error(colors, "out of memory preparing test arguments");
                ret = 1;
            } else {
                int n = 0;
                args[n++] = ironc;
                args[n++] = "test";
                args[n++] = combined_path;
                args[n++] = "--package-root";
                args[n++] = proj_dir;
                for (int i = 0; i < borrow_args.count; i++) args[n++] = borrow_args.items[i];
                if (dev_build(proj, argc, argv)) args[n++] = "--dev";
                int common = n;
                args[n++] = "--packed-source";
                if (fuzz) { args[n++] = "--fuzz"; args[n++] = (char *)fuzz; }
                if (replay) { args[n++] = "--replay"; args[n++] = (char *)replay; }
                if (allocations) args[n++] = (char *)allocations;
                if (filter) { args[n++] = "--"; args[n++] = (char *)filter; }
                ret = spawn_and_wait(ironc, args);
                /* A program with its own main takes no generated input and
                 * marks no region. */
                if (has_standalone && !replay && !allocations) {
                    args[2] = dir;
                    args[common] = NULL;
                    int standalone = spawn_and_wait(ironc, args);
                    if (ret == 0) ret = standalone;
                }
                free(args);
            }
        }
        path_list_free(&borrow_args);
        unpublish_generated(combined_path, tests_final);
        free(ironc);
    }

    if (ret == 0) iron_print_status(colors, "Finished", "all tests passed");

    path_list_free(&vendor_files);
    path_list_free(&project_files);
    path_list_free(&test_files);
    free(proj_dir);
    free(toml_path);
    iron_toml_free(proj);
    return ret;
}

/* ── [ml] backend ───────────────────────────────────────────────────────── */

void iron_project_ml_env(void) {
    const char *env = getenv("IRON_ML_BACKEND");
    if (env && *env) return;
    char *toml_path = find_iron_toml();
    if (!toml_path) return;
    IronProject *proj = iron_toml_parse(toml_path);
    if (proj && proj->ml_backend && !proj->error) {
#ifdef _WIN32
        _putenv_s("IRON_ML_BACKEND", proj->ml_backend);
#else
        setenv("IRON_ML_BACKEND", proj->ml_backend, 1);
#endif
    }
    if (proj) iron_toml_free(proj);
    free(toml_path);
}

/* ── cmd_project dispatcher ─────────────────────────────────────────────── */

static int run_project(const char *cmd, int argc, char **argv) {
    /* --no-c-cache and --no-cache reach every ironc this command starts
     * through the environment (cc_cache.h, result_cache.h); build and run
     * also forward the flag. */
    for (int i = 2; i < argc && strcmp(argv[i], "--") != 0; i++) {
        const char *name = strcmp(argv[i], "--no-c-cache") == 0 ? "IRON_NO_C_CACHE"
                         : strcmp(argv[i], "--no-cache") == 0   ? "IRON_NO_CACHE" : NULL;
        if (!name) continue;
#ifdef _WIN32
        _putenv_s(name, "1");
#else
        setenv(name, "1", 1);
#endif
    }
    /* --offline and --ml-backend likewise (toolchain.h, ml_backend.h):
     * the flag outranks the environment, which outranks [ml] backend. */
    for (int i = 2; i < argc && strcmp(argv[i], "--") != 0; i++) {
        const char *name = NULL, *value = NULL;
        if (strcmp(argv[i], "--offline") == 0) name = "IRON_OFFLINE", value = "1";
        else if (strncmp(argv[i], "--ml-backend=", 13) == 0) name = "IRON_ML_BACKEND", value = argv[i] + 13;
        else if (strcmp(argv[i], "--ml-backend") == 0 && i + 1 < argc) name = "IRON_ML_BACKEND", value = argv[++i];
        if (!name) continue;
#ifdef _WIN32
        _putenv_s(name, value);
#else
        setenv(name, value, 1);
#endif
    }
    iron_project_ml_env();
    if (strcmp(cmd, "build") == 0) return cmd_build(false, argc, argv);
    if (strcmp(cmd, "run") == 0)   return cmd_build(true, argc, argv);
    if (strcmp(cmd, "debug") == 0) {
        g_debug_session = true;
        return cmd_build(true, argc, argv);
    }
    if (strcmp(cmd, "check") == 0) return cmd_check(argc, argv);
    if (strcmp(cmd, "test") == 0)  return cmd_test(argc, argv);
    if (strcmp(cmd, "fmt") == 0) {
        /* fmt not yet supported in project mode */
        fprintf(stderr, "error: 'iron fmt' requires a file argument\n");
        return 1;
    }
    return 1;
}

/* `--format=json` in a package: ironc writes the lines of the diagnostics to
 * standard output, `iron` the last one. */
static int json_project(const char *cmd, int argc, char **argv) {
    const char *tmpdir = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmpdir || !*tmpdir) tmpdir = getenv("TEMP");
    if (!tmpdir || !*tmpdir) tmpdir = ".";
#else
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
#endif
    char path[4200];
    snprintf(path, sizeof(path), "%s/iron_totals_XXXXXX", tmpdir);
    int fd = mkstemp(path);
    if (fd < 0) {
        fprintf(stderr, "error: --format=json: cannot create a file in %s: %s\n", tmpdir,
                strerror(errno));
        return 1;
    }
    close(fd);
#ifdef _WIN32
    _putenv_s(IRON_JSON_TOTALS_ENV, path);
#else
    setenv(IRON_JSON_TOTALS_ENV, path, 1);
#endif
    int ret = run_project(cmd, argc, argv);
    IronJsonTotals totals = { 0 };
    iron_json_totals_read(path, &totals);
    unlink(path);
    iron_json_summary_print(stdout, &totals, ret == 0);
    return ret;
}

int cmd_project(const char *cmd, int argc, char **argv) {
    return iron_json_stream_asked(argc, argv) ? json_project(cmd, argc, argv)
                                              : run_project(cmd, argc, argv);
}
