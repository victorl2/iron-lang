/* borrow_witness.c — a failing run for a borrow-check rejection (#1125).
 * See borrow_witness.h. */

#include "cli/borrow_witness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

void iron_witness_run(const char *path, const char *text, size_t len, IronWitnessRun *out) {
    (void)path; (void)text; (void)len;
    memset(out, 0, sizeof(*out));
    snprintf(out->why_not, sizeof(out->why_not), "witness runs are not available on Windows");
}

#else

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

extern char **environ;

/* How long the build and each run may take. */
#define WITNESS_BUILD_SECONDS 120
#define WITNESS_RUN_SECONDS   20

static bool self_dir(char *buf, size_t size) {
#ifdef __APPLE__
    uint32_t n = (uint32_t)size;
    if (_NSGetExecutablePath(buf, &n) != 0) return false;
    char resolved[PATH_MAX];
    if (realpath(buf, resolved) && strlen(resolved) < size) strcpy(buf, resolved);
#else
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n < 0) return false;
    buf[n] = '\0';
#endif
    char *slash = strrchr(buf, '/');
    if (!slash) return false;
    *slash = '\0';
    return true;
}

/* Run argv with stdout and stderr to `log`, stdin from /dev/null, and the
 * extra environment entry `env` (or none); kill it after `seconds`.
 * Returns the wait status, or -1 when it could not run or was killed. */
static int run(char *const argv[], const char *log, const char *env, int seconds) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    size_t n = 0;
    while (environ[n]) n++;
    char **envp = (char **)calloc(n + 2, sizeof(char *));
    if (!envp) return -1;
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (strncmp(environ[i], "IRON_PANIC_FORMAT=", 18) != 0) envp[k++] = environ[i];
    if (env) envp[k++] = (char *)env;
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    free(envp);
    if (rc != 0) return -1;
    struct timespec tick = { 0, 20 * 1000 * 1000 };
    for (long waited = 0; waited < (long)seconds * 50; waited++) {
        int status;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) return status;
        if (r < 0 && errno != EINTR) return -1;
        nanosleep(&tick, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return -1;
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)(n > 0 ? n : 0) + 1);
    if (buf) {
        size_t got = fread(buf, 1, (size_t)(n > 0 ? n : 0), f);
        buf[got] = '\0';
    }
    fclose(f);
    return buf;
}

/* The string value of "key":"..." in a JSON line, unescaped simply. */
static bool json_field(const char *line, const char *key, char *out, size_t size) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(line, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t k = 0;
    while (*p && *p != '"' && k + 1 < size) {
        if (*p == '\\' && p[1]) p++;
        out[k++] = *p++;
    }
    out[k] = '\0';
    return true;
}

/* The source with the hints that turn the borrow check on blanked out, so
 * the program builds; lines keep their numbers. */
static char *without_hints(const char *text, size_t len) {
    char *s = (char *)malloc(len + 1);
    if (!s) return NULL;
    memcpy(s, text, len);
    s[len] = '\0';
    for (char *p = s; (p = strstr(p, "//iron:")) != NULL; p += 7) {
        const char *k = p + 7;
        if (strncmp(k, "borrow", 6) == 0 || strncmp(k, "strict", 6) == 0)
            for (char *q = p + 2; *q && *q != '\n'; q++) *q = ' ';
    }
    return s;
}

static const char *base(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool write_file(const char *path, const char *text, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

void iron_witness_run(const char *path, const char *text, size_t len, IronWitnessRun *out) {
    memset(out, 0, sizeof(*out));
    if (!strstr(text, "func main(")) {
        snprintf(out->why_not, sizeof(out->why_not), "the file has no `main` to run");
        return;
    }
    char dir[PATH_MAX], ironc[PATH_MAX];
    if (!self_dir(ironc, sizeof(ironc) - 8)) {
        snprintf(out->why_not, sizeof(out->why_not), "the compiler's own path is not known");
        return;
    }
    strcat(ironc, "/ironc");
    const char *tmp = getenv("TMPDIR");
    snprintf(dir, sizeof(dir), "%s/iron-witness-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(dir)) {
        snprintf(out->why_not, sizeof(out->why_not), "no temporary directory");
        return;
    }
    char src[PATH_MAX + 64], bin[PATH_MAX + 64], log[PATH_MAX + 64];
    /* The same file name: the checks and the audit name it. */
    snprintf(src, sizeof(src), "%s/%s", dir, base(path));
    snprintf(bin, sizeof(bin), "%s/witness.bin", dir);
    snprintf(log, sizeof(log), "%s/log.txt", dir);
    char *plain = without_hints(text, len);
    if (!plain || !write_file(src, plain, strlen(plain))) {
        free(plain);
        snprintf(out->why_not, sizeof(out->why_not), "the program could not be written");
        goto done;
    }
    free(plain);
    char *build[] = { ironc, "build", "--borrow-audit", "--no-borrow-check", src, "-o", bin, NULL };
    int st = run(build, log, NULL, WITNESS_BUILD_SECONDS);
    if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        snprintf(out->why_not, sizeof(out->why_not), "the program does not build without the checker");
        goto done;
    }
    out->attempted = true;
    /* Once in JSON, for the audit's function and rule ... */
    char *runv[] = { bin, NULL };
    st = run(runv, log, "IRON_PANIC_FORMAT=json", WITNESS_RUN_SECONDS);
    char *json = slurp(log);
    const char *audit = json ? strstr(json, "{\"borrow_audit\":") : NULL;
    if (st != -1 && !(WIFEXITED(st) && WEXITSTATUS(st) == 0) && audit &&
        json_field(audit, "function", out->function, sizeof(out->function)) &&
        json_field(audit, "rule", out->rule, sizeof(out->rule))) {
        /* ... and once as text, for the message a fixture expects. */
        st = run(runv, log, NULL, WITNESS_RUN_SECONDS);
        char *textlog = slurp(log);
        const char *line = textlog ? strstr(textlog, "iron: ") : NULL;
        if (line) {
            size_t k = 0;
            while (line[k] && line[k] != '\n' && k + 1 < sizeof(out->panic)) k++;
            memcpy(out->panic, line, k);
            out->panic[k] = '\0';
            out->stopped = true;
        }
        free(textlog);
    }
    free(json);
done:
    unlink(src);
    unlink(bin);
    unlink(log);
    rmdir(dir);
}

#endif /* _WIN32 */

bool iron_witness_confirms(const IronWitnessRun *run, const char *rule, const char *function) {
    if (!run->stopped || !rule || !function || strcmp(run->function, function) != 0) return false;
    /* `B1/B2` names both. */
    const char *p = run->rule;
    size_t n = strlen(rule);
    while ((p = strstr(p, rule)) != NULL) {
        if (p[n] == '\0' || p[n] == '/') return true;
        p += n;
    }
    return false;
}

#ifndef _WIN32
char *iron_witness_store(const char *dir, const char *path, const char *text, size_t len,
                         const char *expected, const IronWitnessRun *wr) {
    char stem[256];
    snprintf(stem, sizeof(stem), "%s", base(path));
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';
    char p[PATH_MAX + 300], wdir[PATH_MAX + 16];
    snprintf(wdir, sizeof(wdir), "%s/witness", dir);
    mkdir(dir, 0755);
    mkdir(wdir, 0755);
    /* A trap that is already there keeps its files. */
    snprintf(p, sizeof(p), "%s/%s.expected", dir, stem);
    if (access(p, F_OK) != 0) {
        FILE *f = fopen(p, "wb");
        if (!f) return NULL;
        fprintf(f, "%s\n", expected);
        if (fclose(f) != 0) return NULL;
    }
    snprintf(p, sizeof(p), "%s/%s.iron", dir, stem);
    if (access(p, F_OK) != 0 && !write_file(p, text, len)) return NULL;
    char *trap = strdup(p);
    /* The runnable sibling: the marker first, then the program without
     * the hints, so it builds and stops at the check. */
    char *plain = without_hints(text, len);
    snprintf(p, sizeof(p), "%s/%s.iron", wdir, stem);
    FILE *f = plain ? fopen(p, "wb") : NULL;
    if (f) {
        fprintf(f, "-- @expect-panic: %s\n", wr->panic);
        fprintf(f, "-- The run that confirms %s.iron: `iron check --emit-witness` stored it.\n",
                stem);
        fputs(plain, f);
        fclose(f);
    }
    free(plain);
    return trap;
}
#else
char *iron_witness_store(const char *dir, const char *path, const char *text, size_t len,
                         const char *expected, const IronWitnessRun *wr) {
    (void)dir; (void)path; (void)text; (void)len; (void)expected; (void)wr;
    return NULL;
}
#endif
