/*
 * iron init — scaffold a new Iron project (binary or library).
 *
 * Creates:
 *   iron.toml        — project manifest
 *   src/main.iron    — hello-world entry (bin) OR
 *   src/lib.iron     — library entry (--lib)
 *   .gitignore       — /target/
 *   AGENTS.md        — what a coding agent needs to write Iron
 * And runs `git init` if no .git directory exists.
 *
 * All file writes are non-destructive: existing files are skipped.
 */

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
#endif

#include "project/color.h"
#include "project/guide.h"
#include "project/init.h"
#include "project/iron_project.h"
#include "cli/version.h"

/* ── write_if_absent ────────────────────────────────────────────────────── */

/*
 * Write content to path only if the file does not already exist.
 * Returns:  1  — file created
 *           0  — file already exists (skipped)
 *          -1  — error
 */
static int write_if_absent(const char *path, const char *content) {
    struct stat st;
    if (stat(path, &st) == 0) {
        return 0; /* already exists — skip */
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "error: cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t len = strlen(content);
    if (fwrite(content, 1, len, f) != len) {
        fprintf(stderr, "error: write failed for %s: %s\n", path, strerror(errno));
        fclose(f);
        return -1;
    }
    fclose(f);
    return 1;
}

/* ── compute_minor_floor_version ────────────────────────────────────────── */

/*
 * Compute the major.minor.0 floor of IRON_VERSION_STRING for the iron init
 * template's `iron = ">= X.Y.0"` line (Phase 95 PIN-04). The minor floor
 * keeps the pin loose enough that the freshly scaffolded project always
 * builds on the compiler that scaffolded it. Returns the heap "X.Y.0"
 * string (caller must free) or NULL on parse failure (caller falls back
 * to omitting the iron line).
 */
static char *compute_minor_floor_version(void) {
    int major = 0, minor = 0;
    if (sscanf(IRON_VERSION_STRING, "%d.%d.", &major, &minor) != 2) {
        return NULL;
    }
    /* A pre-release compiler (4.2.0-alpha) sorts below 4.2.0, so a
     * major.minor.0 floor would reject the compiler that wrote it; pin
     * the running version itself instead. */
    if (strchr(IRON_VERSION_STRING, '-'))
        return strdup(IRON_VERSION_STRING);
    char buf[64];
    snprintf(buf, sizeof(buf), "%d.%d.0", major, minor);
    char *out = (char *)malloc(strlen(buf) + 1);
    if (!out) return NULL;
    strcpy(out, buf);
    return out;
}

/* ── cmd_init ───────────────────────────────────────────────────────────── */

int cmd_init(int argc, char **argv) {
    /* Parse --lib and an optional package name. `iron init <name>` creates
     * <name>/ and scaffolds the package there (like `cargo new`); without a
     * name the current directory is used and named after its basename. */
    bool is_lib = false;
    const char *name_arg = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--lib") == 0) {
            is_lib = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "error: unknown flag '%s' for 'iron init'\n", argv[i]);
            return 1;
        } else if (!name_arg) {
            name_arg = argv[i];
        } else {
            fprintf(stderr, "error: unexpected argument '%s' for 'iron init'\n"
                            "usage: iron init [--lib] [name]\n", argv[i]);
            return 1;
        }
    }

    bool colors = iron_color_init();

    if (name_arg) {
        bool valid = (name_arg[0] == '_' ||
                      (name_arg[0] >= 'a' && name_arg[0] <= 'z') ||
                      (name_arg[0] >= 'A' && name_arg[0] <= 'Z'));
        for (const char *c = name_arg; valid && *c; c++) {
            valid = (*c == '_' || *c == '-' ||
                     (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                     (*c >= '0' && *c <= '9'));
        }
        if (!valid) {
            fprintf(stderr, "error: invalid package name '%s': use letters, digits,"
                            " '_' and '-', starting with a letter or '_'\n", name_arg);
            return 1;
        }
        struct stat dst;
        if (stat(name_arg, &dst) == 0) {
            fprintf(stderr, "error: destination '%s' already exists\n", name_arg);
            return 1;
        }
#ifdef _WIN32
        if (_mkdir(name_arg) != 0) {
#else
        if (mkdir(name_arg, 0755) != 0) {
#endif
            fprintf(stderr, "error: cannot create %s/: %s\n", name_arg, strerror(errno));
            return 1;
        }
        if (chdir(name_arg) != 0) {
            fprintf(stderr, "error: cannot enter %s/: %s\n", name_arg, strerror(errno));
            return 1;
        }
    }

    /* Derive package name from current directory basename */
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        fprintf(stderr, "error: cannot determine current directory: %s\n",
                strerror(errno));
        return 1;
    }

    const char *pkg_name = strrchr(cwd, '/');
#ifdef _WIN32
    {
        const char *pkg_name_win = strrchr(cwd, '\\');
        if (pkg_name_win > pkg_name) pkg_name = pkg_name_win;
    }
#endif
    pkg_name = (pkg_name != NULL) ? pkg_name + 1 : cwd;
    /* The directory name becomes the manifest's name and the output file
     * name: characters neither may hold become '_' (a double quote wrote
     * a manifest that read as another name). */
    char safe_name[4096];
    snprintf(safe_name, sizeof(safe_name), "%s", pkg_name);
    for (char *c = safe_name; *c; c++)
        if ((unsigned char)*c < 0x20 || *c == 0x7f || strchr("/\\:\"<>|?*", *c)) *c = '_';
    if (safe_name[0] == '\0' || strcmp(safe_name, ".") == 0 || strcmp(safe_name, "..") == 0)
        snprintf(safe_name, sizeof(safe_name), "package");
    pkg_name = safe_name;

    /* ── iron.toml ──────────────────────────────────────────────────────── */
    /* Phase 95 PIN-04: emit the [package].iron field with a major.minor.0
     * floor computed from IRON_VERSION_STRING so the scaffolded project
     * always satisfies its own pin on the compiler that scaffolded it.
     * If parsing the running version fails, fall back to omitting the
     * iron line (PIN-04 backward-compat path). */
    char toml_content[1024];
    char *floor = compute_minor_floor_version();
    if (floor) {
        snprintf(toml_content, sizeof(toml_content),
                 "[package]\n"
                 "name = \"%s\"\n"
                 "version = \"0.1.0\"\n"
                 "type = \"%s\"\n"
                 "iron = \">= %s\"  # Minimum iron compiler version. Update when adopting features that require a newer compiler.\n"
                 "\n"
                 "# Iron has no package manager. To use third-party code, copy its\n"
                 "# source into vendor/; `iron build` compiles it with this project.\n",
                 pkg_name, is_lib ? "lib" : "bin", floor);
        free(floor);
    } else {
        snprintf(toml_content, sizeof(toml_content),
                 "[package]\n"
                 "name = \"%s\"\n"
                 "version = \"0.1.0\"\n"
                 "type = \"%s\"\n"
                 "\n"
                 "# Iron has no package manager. To use third-party code, copy its\n"
                 "# source into vendor/; `iron build` compiles it with this project.\n",
                 pkg_name, is_lib ? "lib" : "bin");
    }

    if (write_if_absent("iron.toml", toml_content) < 0) return 1;

    /* ── src/ directory ─────────────────────────────────────────────────── */
#ifdef _WIN32
    _mkdir("src");
#else
    if (mkdir("src", 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "error: cannot create src/: %s\n", strerror(errno));
        return 1;
    }
#endif

    /* ── source file ────────────────────────────────────────────────────── */
    if (is_lib) {
        /* Phase 94 LIB-04: lib template uses `pub` so it compiles as a real
         * archive on first build (no empty-pub-surface warning) and exercises
         * the Phase 93 top-level pub keyword. The function name `hello` is
         * fixed (locked by 94-CONTEXT.md) so the lib_init_smoke.sh test in
         * Plan 94-04 can grep for it via nm. */
        char lib_content[512];
        snprintf(lib_content, sizeof(lib_content),
                 "pub func hello() -> String {\n"
                 "    return \"Hello from %s!\"\n"
                 "}\n",
                 pkg_name);
        if (write_if_absent("src/lib.iron", lib_content) < 0) return 1;
    } else {
        const char *main_content =
            "func main() {\n"
            "    println(\"Hello, Iron!\")\n"
            "}\n";
        if (write_if_absent("src/main.iron", main_content) < 0) return 1;
    }

    /* ── .gitignore ─────────────────────────────────────────────────────── */
    if (write_if_absent(".gitignore", "/target/\n") < 0) return 1;

    /* ── AGENTS.md ──────────────────────────────────────────────────────── */
    /* The file of the installed documentation, so it describes this version.
     * A project is complete without it: a missing one is said, not fatal. */
    char *agents = iron_docs_read("AGENTS.md");
    if (agents) {
        int wrote = write_if_absent("AGENTS.md", agents);
        free(agents);
        if (wrote < 0) return 1;
    } else {
        fprintf(stderr, "warning: AGENTS.md was not written: this installation of Iron has no documentation\n");
    }

    /* ── git init (if no .git present) ─────────────────────────────────── */
    struct stat git_st;
    if (stat(".git", &git_st) != 0) {
        char *git_argv[] = { "git", "init", "-q", NULL };
        spawn_and_wait("git", git_argv); /* ignore failure — git may not be installed */
    }

    /* ── success status ─────────────────────────────────────────────────── */
    char detail[512];
    snprintf(detail, sizeof(detail), "%s `%s` package",
             is_lib ? "library" : "binary", pkg_name);
    iron_print_status(colors, "Created", detail);

    return 0;
}
