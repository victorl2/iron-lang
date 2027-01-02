/*
 * iron - The Iron project tool
 *
 * Discovers and invokes `ironc` for single-file workflows.
 * Implements iron init, build, run, check, test for iron.toml projects.
 * Shows Cargo-style help for project commands.
 *
 * Iron deliberately has no package manager: there is no registry, no
 * fetching, and no lockfile. Third-party code is vendored into the
 * project's vendor/ directory and compiled with the project.
 *
 * Design: iron does NOT link iron_compiler — clean process boundary.
 * It discovers ironc as a sibling binary and spawns it.
 */

#include <stdio.h>
#include "version_json.h"
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include "util/os.h"
#include <errno.h>

#ifdef __APPLE__
#  include <mach-o/dyld.h>
#endif

#ifdef _WIN32
#  include <windows.h>
#  include <process.h>
#else
#  include <unistd.h>
#  include <spawn.h>
#  include <sys/wait.h>
#endif

#include "project/color.h"
#include "project/guide.h"
#include "project/init.h"
#include "project/project_build.h"
#include "project/iron_project.h"
#include "cli/version.h"
#include "cli/toolchain.h"
#include "cli/help_registry.h"

#ifndef IRON_GIT_HASH
#define IRON_GIT_HASH "unknown"
#endif
#ifndef IRON_BUILD_DATE
#define IRON_BUILD_DATE "unknown"
#endif

#ifndef _WIN32
extern char **environ;
#endif

/* ── Platform: resolve full path of current executable ─────────────────── */

int iron_self_path(char *buf, size_t buf_size) {
#ifdef __APPLE__
    uint32_t size = (uint32_t)buf_size;
    if (_NSGetExecutablePath(buf, &size) != 0) return -1;
    /* _NSGetExecutablePath returns the path the program was started by,
     * which is the symlink when `iron` is a link on PATH (a bin/ symlink
     * into an install tree). Resolve it so ironc is found next to the real
     * binary, as /proc/self/exe already does on Linux. */
    char resolved[PATH_MAX];
    if (realpath(buf, resolved) != NULL && strlen(resolved) < buf_size) {
        memcpy(buf, resolved, strlen(resolved) + 1);
    }
    return 0;
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", buf, buf_size - 1);
    if (n < 0) return -1;
    buf[n] = '\0';
    return 0;
#elif defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)buf_size);
    if (n == 0 || n >= (DWORD)buf_size) return -1;
    return 0;
#else
    (void)buf; (void)buf_size;
    return -1;
#endif
}

/* ── ironc discovery ────────────────────────────────────────────────────── */

/*
 * find_ironc: returns malloc'd absolute path to the ironc binary.
 * Strategy: resolve own path, replace "iron" with "ironc" in filename.
 * Falls back to "ironc" (PATH search) if sibling not found.
 */
char *find_ironc(void) {
    char self_path[4096];
    if (iron_self_path(self_path, sizeof(self_path)) != 0) {
        return strdup("ironc");
    }

    /* Find last path separator */
    char *last_sep = strrchr(self_path, '/');
#ifdef _WIN32
    {
        char *last_sep_win = strrchr(self_path, '\\');
        if (last_sep_win > last_sep) last_sep = last_sep_win;
    }
#endif

    if (!last_sep) return strdup("ironc");

    /* Check the filename portion */
    char *filename = last_sep + 1;

#ifdef _WIN32
    /* On Windows: replace "iron.exe" with "ironc.exe" */
    if (strcmp(filename, "iron.exe") == 0 || strcmp(filename, "Iron.exe") == 0) {
        strcpy(filename, "ironc.exe");
    } else {
        return strdup("ironc");
    }
#else
    /* On Unix: replace "iron" with "ironc" */
    if (strcmp(filename, "iron") == 0) {
        strcpy(filename, "ironc");
    } else {
        return strdup("ironc");
    }
#endif

    /* Verify the sibling exists */
    struct stat st;
    if (stat(self_path, &st) == 0) {
        return strdup(self_path);
    }

    /* Fallback: rely on PATH */
    return strdup("ironc");
}

/* ── Subprocess invocation ──────────────────────────────────────────────── */

#ifdef _WIN32
/* A console child normally attaches to the parent's console. When an editor
 * or a shell redirects a stream, explicitly pass that pipe or file to the
 * child. Restrict inheritance to the three private copies. */
static BOOL spawn_with_stdio(char *cmd, PROCESS_INFORMATION *pi) {
    HANDLE streams[] = { GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE),
                         GetStdHandle(STD_ERROR_HANDLE) };
    STARTUPINFOEXA si = {0};
    DWORD mode;
    bool redirected = false;
    for (int i = 0; i < 3; i++) {
        if (streams[i] && streams[i] != INVALID_HANDLE_VALUE && !GetConsoleMode(streams[i], &mode))
            redirected = true;
    }
    if (!redirected) {
        si.StartupInfo.cb = sizeof(STARTUPINFOA);
        return CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si.StartupInfo, pi);
    }

    HANDLE copies[3] = {0};
    HANDLE process = GetCurrentProcess();
    SECURITY_ATTRIBUTES inheritable = {sizeof(SECURITY_ATTRIBUTES), NULL, TRUE};
    BOOL started = FALSE;
    bool initialized = false;
    SIZE_T bytes = 0;
    DWORD error;
    for (int i = 0; i < 3; i++) {
        if (!streams[i] || streams[i] == INVALID_HANDLE_VALUE) {
            /* STARTF_USESTDHANDLES requires a valid handle for every stream,
             * including a stream a GUI parent did not supply. */
            copies[i] = CreateFileA("NUL", i == 0 ? GENERIC_READ : GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (copies[i] == INVALID_HANDLE_VALUE) goto cleanup;
        } else if (!DuplicateHandle(process, streams[i], process, &copies[i], 0, TRUE,
                                    DUPLICATE_SAME_ACCESS)) {
            goto cleanup;
        }
    }

    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    if (!bytes) goto cleanup;
    si.lpAttributeList = malloc(bytes);
    if (!si.lpAttributeList) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        goto cleanup;
    }
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) goto cleanup;
    initialized = true;
    if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   copies, sizeof(copies), NULL, NULL)) goto cleanup;
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = copies[0];
    si.StartupInfo.hStdOutput = copies[1];
    si.StartupInfo.hStdError = copies[2];
    started = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                             NULL, NULL, &si.StartupInfo, pi);

cleanup:
    error = GetLastError();
    if (initialized) DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    for (int i = 0; i < 3; i++)
        if (copies[i] && copies[i] != INVALID_HANDLE_VALUE) CloseHandle(copies[i]);
    if (!started) SetLastError(error);
    return started;
}
#endif

/*
 * spawn_and_wait: spawn an arbitrary program with argv (NULL-terminated).
 * Returns the child exit code, or 1 on spawn failure.
 */
int spawn_and_wait(const char *prog, char *const argv[]) {
#ifdef _WIN32
    /* Build command line string for CreateProcess */
    char cmd[32768];
    int pos = snprintf(cmd, sizeof(cmd), "\"%s\"", prog);
    for (int i = 1; argv[i] != NULL && pos < (int)sizeof(cmd) - 1; i++) {
        pos += snprintf(cmd + pos, sizeof(cmd) - (size_t)pos, " \"%s\"", argv[i]);
    }

    PROCESS_INFORMATION pi;
    if (!spawn_with_stdio(cmd, &pi)) {
        fprintf(stderr, "error: failed to spawn %s (error %lu)\n", prog, GetLastError());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)exit_code;
#else
    pid_t pid;
    int status = posix_spawnp(&pid, prog, NULL, NULL,
                               (char *const *)argv, environ);
    if (status != 0) {
        fprintf(stderr, "error: failed to spawn %s: %s\n", prog, strerror(status));
        return 1;
    }

    int wstatus;
    if (waitpid(pid, &wstatus, 0) < 0) {
        fprintf(stderr, "error: waitpid failed: %s\n", strerror(errno));
        return 1;
    }
    if (WIFEXITED(wstatus)) {
        return WEXITSTATUS(wstatus);
    }
    if (WIFSIGNALED(wstatus)) {
        /* A crashing compiler must not look like an ordinary failed build. */
        int sig = WTERMSIG(wstatus);
        fprintf(stderr, "error: %s crashed (%s); this is a compiler bug, "
                        "please report it\n", prog, strsignal(sig));
        return 128 + sig;
    }
    return 1;
#endif
}

/* ── Argument inspection ────────────────────────────────────────────────── */

/*
 * has_iron_file_arg: returns 1 if any argument (after the subcommand)
 * ends in ".iron". Option values and the program's arguments after --
 * do not select single-file mode.
 */
static int has_iron_file_arg(int argc, char **argv) {
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) break;
        if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0 ||
            strcmp(argv[i], "--target") == 0 || strcmp(argv[i], "--target-cpu") == 0 ||
            strcmp(argv[i], "--simd") == 0 || strcmp(argv[i], "--ml-backend") == 0) {
            i++;
            continue;
        }
        if (argv[i][0] == '-') continue;
        size_t len = strlen(argv[i]);
        if (len > 5 && strcmp(argv[i] + len - 5, ".iron") == 0) {
            return 1;
        }
    }
    return 0;
}

/*
 * forward_to_ironc: spawn ironc with argv[1..] forwarded verbatim.
 * Returns ironc's exit code.
 */
int forward_to_ironc(int argc, char **argv) {
    char *ironc_path = find_ironc();

    /* Build argv array: [ironc_path, argv[1], argv[2], ..., NULL] */
    char **new_argv = (char **)malloc((size_t)(argc + 1) * sizeof(char *));
    if (!new_argv) {
        fprintf(stderr, "error: out of memory\n");
        free(ironc_path);
        return 1;
    }
    new_argv[0] = ironc_path;
    for (int i = 1; i < argc; i++) {
        new_argv[i] = argv[i];
    }
    new_argv[argc] = NULL;

    int ret = spawn_and_wait(ironc_path, (char *const *)new_argv);
    free(new_argv);
    free(ironc_path);
    return ret;
}

/* ── Help and version ───────────────────────────────────────────────────── */

static void print_version(void) {
    printf("iron %s (%s %s)\n",
           IRON_VERSION_STRING, IRON_GIT_HASH, IRON_BUILD_DATE);
    iron_toolchain_print_version(stdout);
}

/*
 * print_help: forwards to the central help registry. The `colors` parameter
 * is preserved for caller signature stability (the unknown-command branch
 * passes it); registry output is uncolored in v3.2.
 */
static void print_help(bool colors) {
    (void)colors;
    iron_help_print_all("iron", stdout);
}

/*
 * argv_contains_help: scan argv[start..argc) for --help or -h.
 * Returns 1 if found anywhere, 0 otherwise. Phase 97 HELP-01 pre-dispatch
 * scan helper: lets main() short-circuit to subcommand-scoped help BEFORE
 * any subcommand handler runs, so commands like `iron init --help` print
 * help and exit 0 instead of scaffolding files.
 */
static int argv_contains_help(int argc, char **argv, int start) {
    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            return 1;
        }
    }
    return 0;
}

/* ── Entry point ────────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
    bool colors = iron_color_init();

    /* No args: show help (exit 0 — Cargo-style, unlike ironc which exits 1) */
    if (argc < 2) {
        print_help(colors);
        return 0;
    }

    const char *cmd = argv[1];

    /* Global flags */
    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-v") == 0) {
        if (argc == 3 && strcmp(argv[2], "--json") == 0) {
            iron_print_version_json();
            return 0;
        }
        print_version();
        return 0;
    }
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        iron_help_print_all("iron", stdout);
        return 0;
    }

    /*
     * Phase 97 HELP-01: pre-dispatch --help scan. If argv[1] is a known
     * subcommand AND --help/-h appears anywhere in argv[2..argc), print
     * subcommand-scoped help and exit 0 BEFORE the subcommand handler
     * runs. This is what makes `iron init --help` not scaffold files,
     * `iron build --help` not create target/, and so on (HELP-02).
     */
    {
        static const char *KNOWN_SUBS[] = {
            "init", "build", "run", "check", "fmt", "test", "debug", "dap", "guide", "explain", NULL
        };
        int is_known_sub = 0;
        for (int i = 0; KNOWN_SUBS[i]; i++) {
            if (strcmp(cmd, KNOWN_SUBS[i]) == 0) { is_known_sub = 1; break; }
        }
        if (is_known_sub && argv_contains_help(argc, argv, 2)) {
            iron_help_print_subcommand("iron", cmd, stdout);
            return 0;
        }
    }

    /* init subcommand */
    if (strcmp(cmd, "init") == 0) {
        return cmd_init(argc, argv);
    }

    /* guide, explain: the documentation installed with this version (#3247). */
    if (strcmp(cmd, "guide") == 0) return cmd_guide(argc, argv);
    if (strcmp(cmd, "explain") == 0) return cmd_explain(argc, argv);

    /* toolchain: ironc owns the lookup; forward as is (including --help). */
    if (strcmp(cmd, "toolchain") == 0) {
        return forward_to_ironc(argc, argv);
    }

    /* ml: the backend of `import ml`; ironc owns it. In a package, its
     * [ml] backend is the selection `iron ml status` shows. */
    if (strcmp(cmd, "ml") == 0) {
        iron_project_ml_env();
        return forward_to_ironc(argc, argv);
    }

    /* dap: the debug adapter for editors (#312, #347). */
    if (strcmp(cmd, "dap") == 0 || strcmp(cmd, "debug") == 0) {
        char self_path[4096];
        if (iron_self_path(self_path, sizeof(self_path)) != 0)
            snprintf(self_path, sizeof(self_path), "iron");
        /* --check: what debugging needs here, and how to get it. */
        for (int i = 2; i < argc; i++)
            if (strcmp(argv[i], "--check") == 0) return iron_debug_check(self_path);
        if (strcmp(cmd, "dap") == 0) return iron_dap(self_path, argc, argv);
    }

    /* debug: build with --debug and start a debugger (#312). */
    if (strcmp(cmd, "debug") == 0) {
        if (has_iron_file_arg(argc, argv)) return iron_debug_file(argc, argv);
        return cmd_project(cmd, argc, argv);
    }

    /* Known subcommands */
    if (strcmp(cmd, "build") == 0 || strcmp(cmd, "run") == 0 ||
        strcmp(cmd, "check") == 0 || strcmp(cmd, "fmt") == 0 ||
        strcmp(cmd, "test") == 0) {

        /* If a .iron file argument is present, forward to ironc silently.
         * `fmt --migrate-comments` takes directories too: ironc walks them. */
        bool migrate = false;
        for (int i = 2; i < argc; i++)
            if (strcmp(argv[i], "--migrate-comments") == 0) migrate = true;
        if (migrate || has_iron_file_arg(argc, argv)) {
            return forward_to_ironc(argc, argv);
        }

        /* No file arg: project mode (iron.toml) */
        return cmd_project(cmd, argc, argv);
    }

    /* Unknown command: a short error and where to look, not the whole help
     * (which scrolled the error itself off the screen). */
    fprintf(stderr, "iron: unknown command '%s'\n", cmd);
    if (strcmp(cmd, "new") == 0)
        fprintf(stderr, "  to create a package, run: iron init <name>\n");
    fprintf(stderr, "Run 'iron --help' to see the commands.\n");
    (void)colors;
    return 1;
}
