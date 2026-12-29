/* result_cache.c: the kept results of whole commands (result_cache.h).
 *
 * <dir>/<key>.r is one entry, text, a line for each thing the result was
 * made from:
 *
 *   iron-result 2
 *   F <digest> <path>              a file that was read, by content
 *   N <path>                       a path that was not there
 *   E <f|d|o> <path>               one that was: a file, a directory, other
 *   L <sha256> <path>              a directory that was listed, by its names
 *   I <size> <mtime> <ctime> <inode> <path>   a program that was run
 *   C <sha256> <n>, then n lines   a command of the C compiler's driver that
 *                                  only prints what it would do, by its answer
 *   O <digest> <path>              what the command made
 *   T <1|2> <n>, then n bytes      what it printed, in order
 *   end <sha256>                   of everything above
 *
 * <dir>/<key>.bin is the test program of a test entry. Every file is
 * written under a temporary name and renamed into place. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* fopencookie */
#endif
#include "cli/result_cache.h"
#include "cli/version.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A recorded run writes to standard output and error through streams that
 * keep a copy, which needs a C library that can make one and lets `stdout`
 * be assigned. A sanitizer build of the compiler keeps nothing: its reports
 * are not made through them. To run this file under a sanitizer, build with
 * -DIRON_RESULT_CACHE_SANITIZED and run
 * tests/integration/command_cache/edits.py with --sanitized. */
#include "runtime/iron_runtime.h"   /* IRON_SANITIZED_BUILD */
#if (defined(__GLIBC__) || defined(__APPLE__)) && \
    (!defined(IRON_SANITIZED_BUILD) || defined(IRON_RESULT_CACHE_SANITIZED))
#define RESULT_CACHE 1
#endif

#ifndef RESULT_CACHE

bool iron_result_cache_begin(int argc, char **argv, int *status) {
    (void)argc; (void)argv; (void)status;
    return false;
}
void iron_result_cache_end(int status) { (void)status; }
bool iron_result_cache_recording(void) { return false; }
void iron_result_cache_linked(const char *clang, const char *const *argv, int argc,
                              const char *output, const IronCcUnit *units, int n,
                              const char *depfile) {
    (void)clang; (void)argv; (void)argc; (void)output; (void)units; (void)n; (void)depfile;
}
const char *iron_result_cache_test_program(void) { return NULL; }
void iron_result_cache_keep_test_program(const char *path) { (void)path; }

#else

/* This file is the recorder: it calls the plain functions. */
#include "util/io_record.h"
#undef fopen
#undef stat
#undef access
#undef opendir
#undef open
#undef popen
#undef posix_spawn
#undef posix_spawnp
#undef dlopen

#include "lsp/store/sha256.h"
#include "parser/decl_text.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/utsname.h>
#define ST_MTIM(st) ((st).st_mtimespec)
#define ST_CTIM(st) ((st).st_ctimespec)
#else
#include <link.h>
#define ST_MTIM(st) ((st).st_mtim)
#define ST_CTIM(st) ((st).st_ctim)
#endif

extern char **environ;

#define MAGIC "iron-result 2"
#define PATH_CAP 4500
#define KEEP_ENTRIES 16         /* commands with a kept result, newest first */
#define KEEP_PROGRAMS 2         /* test programs */
#define FRESH_SECONDS 2         /* a change this recent may share its time with the next one */

typedef enum { CMD_CHECK, CMD_BUILD, CMD_TEST } Cmd;

typedef struct { long long size, mtime, mtime_ns, ctime, ctime_ns, ino; } Ident;

typedef struct {
    char    kind;               /* the letter of its line */
    char   *path;
    char    what;               /* E: f, d or o */
    uint8_t digest[32];         /* F, L, C */
    Ident   id;                 /* F, I */
    bool    fresh;              /* F: changed just before it was read */
    char  **args;               /* C */
} Input;

typedef struct { int fd; size_t off, len; } Chunk;

static struct {
    bool     on;                /* this run is recorded */
    bool     trace;             /* IRON_RESULT_CACHE_TRACE: say what happens, for the tests */
    Cmd      cmd;
    char     dir[PATH_CAP - 200];
    char     key[65];
    const char *output;         /* build: the program */
    bool     linked;
    uint8_t  made[32];          /* the digest of the program that was linked */
    long long since;            /* when the command began */
    Input   *inputs;
    struct { char *key; int value; } *seen;      /* kind + path */
    struct { char *key; int value; } *written;   /* files this process wrote */
    char    *text;              /* what was printed */
    Chunk   *chunks;
    char     program[PATH_CAP]; /* test: the kept program, linked for this process */
} S;

/* The borrow checker's threads may read and print too. */
static pthread_mutex_t s_lock;

/* ── Digests ──────────────────────────────────────────────────────────── */

static void h_str(IlspSha256Ctx *c, const char *s) {
    ilsp_sha256_update(c, s, strlen(s) + 1);
}

static void h_int(IlspSha256Ctx *c, long long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    h_str(c, buf);
}

/* The content of a file: the 128-bit digest that the kept checks use for the
 * same text (decl_text.h), and the size. It has to tell an edited file from
 * the one that was read, not to withstand somebody making two that agree, and
 * a check of a large package spent most of its time on SHA-256 of its text. */
static bool digest_file(const char *path, uint8_t out[32]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    /* fread fills the buffer except at the end of the file, so equal contents
     * are digested in equal pieces. */
    static _Alignas(8) uint8_t buf[1 << 16];
    Iron_Digest d = iron_digest_start(0x46);
    uint64_t size = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        iron_digest_bytes(&d, buf, n);
        size += n;
    }
    bool ok = !ferror(f);
    fclose(f);
    d = iron_digest_end(d);
    memset(out, 0, 32);
    memcpy(out, &d, sizeof(d));
    memcpy(out + sizeof(d), &size, sizeof(size));
    return ok;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void free_strings(char **list) {
    for (ptrdiff_t i = 0; i < arrlen(list); i++) free(list[i]);
    arrfree(list);
}

static bool digest_names(const char *path, uint8_t out[32]) {
    DIR *d = opendir(path);
    if (!d) return false;
    char **names = NULL;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) arrput(names, strdup(e->d_name));
    closedir(d);
    if (arrlen(names) > 1) qsort(names, (size_t)arrlen(names), sizeof(*names), cmp_str);
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    for (ptrdiff_t i = 0; i < arrlen(names); i++) h_str(&c, names[i]);
    ilsp_sha256_final(&c, out);
    free_strings(names);
    return true;
}

static Ident ident_of(const struct stat *st) {
    return (Ident){ (long long)st->st_size, (long long)ST_MTIM(*st).tv_sec,
                    (long long)ST_MTIM(*st).tv_nsec, (long long)ST_CTIM(*st).tv_sec,
                    (long long)ST_CTIM(*st).tv_nsec, (long long)st->st_ino };
}

static bool same_ident(const Ident *a, const Ident *b) {
    return a->size == b->size && a->mtime == b->mtime && a->mtime_ns == b->mtime_ns &&
           a->ctime == b->ctime && a->ctime_ns == b->ctime_ns && a->ino == b->ino;
}

/* What is at `path`: 'f', 'd', 'o', 'n' for nothing, 0 when that cannot be
 * told (a directory that may not be searched). */
static char what_is(const char *path, struct stat *st) {
    if (stat(path, st) != 0) return errno == ENOENT || errno == ENOTDIR ? 'n' : 0;
    return S_ISREG(st->st_mode) ? 'f' : S_ISDIR(st->st_mode) ? 'd' : 'o';
}

/* ── The C compiler's driver ──────────────────────────────────────────── */

/* Runs `args` (a command that only prints) and gives what it prints on both
 * streams. The driver gives its intermediate object a fresh name each time:
 * the changing part of null-1a2b3c.o is taken out. malloc'd, or NULL. */
static char *ask(char *const *args) {
    int fds[2];
    if (pipe(fds) != 0) return NULL;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    pid_t pid;
    int rc = posix_spawn(&pid, args[0], &fa, NULL, args, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) { close(fds[0]); return NULL; }
    char *text = NULL;
    char buf[8192];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
        if (n > 0) memcpy(arraddnptr(text, n), buf, (size_t)n);
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) { arrfree(text); return NULL; }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || arrlen(text) == 0) {
        arrfree(text);
        return NULL;
    }
    char *out = malloc((size_t)arrlen(text) + 1);
    size_t w = 0;
    for (ptrdiff_t i = 0; out && i < arrlen(text); i++) {
        out[w++] = text[i];
        if (w < 5 || memcmp(out + w - 5, "null-", 5) != 0) continue;
        ptrdiff_t k = i + 1;
        while (k < arrlen(text) && strchr("0123456789abcdef", text[k]) && text[k]) k++;
        if (k + 1 < arrlen(text) && text[k] == '.' && text[k + 1] == 'o') i = k - 1;
    }
    if (out) out[w] = '\0';
    arrfree(text);
    return out;
}

/* ── Recording ────────────────────────────────────────────────────────── */

static void note(const char *what, const char *detail) {
    if (!S.trace) return;
    char line[PATH_CAP + 200];
    int n = snprintf(line, sizeof(line), "result cache: %s%s%s\n", what, detail ? ": " : "",
                     detail ? detail : "");
    if (n > 0) (void)!write(STDERR_FILENO, line, n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

static void free_inputs(void) {
    for (ptrdiff_t i = 0; i < arrlen(S.inputs); i++) {
        free(S.inputs[i].path);
        free_strings(S.inputs[i].args);
    }
    arrfree(S.inputs);
    shfree(S.seen);
    shfree(S.written);
}

/* What was printed stays in S.text. The streams stay too, now without the
 * copy: another thread may be printing. */
static void stop_recording(void) {
    iron_io_recorder = NULL;
    S.on = false;
}

static void poison(const char *why) {
    if (!S.on) return;
    stop_recording();
    note("not kept", why);
    free_inputs();
    arrfree(S.text);
    arrfree(S.chunks);
}

/* The input `kind path`, new or the one there is (*is_new says which).
 * NULL when it cannot be written down. */
static Input *input_at(char kind, const char *path, bool *is_new) {
    if (!path[0] || strchr(path, '\n') || strlen(path) >= PATH_CAP) {
        poison("a path that cannot be written down");
        return NULL;
    }
    char name[PATH_CAP + 2];
    snprintf(name, sizeof(name), "%c%s", kind, path);
    ptrdiff_t i = shgeti(S.seen, name);
    *is_new = i < 0;
    if (i >= 0) return &S.inputs[S.seen[i].value];
    Input in;
    memset(&in, 0, sizeof(in));
    in.kind = kind;
    in.path = strdup(path);
    shput(S.seen, name, (int)arrlen(S.inputs));
    arrput(S.inputs, in);
    return &S.inputs[arrlen(S.inputs) - 1];
}

static void record_probe(const char *path) {
    if (!S.on) return;
    struct stat st;
    char w = what_is(path, &st);
    if (!w) { poison(path); return; }
    bool is_new;
    Input *in = input_at(w == 'n' ? 'N' : 'E', path, &is_new);
    if (in) in->what = w;
}

static void record_file(const char *path, const char *mode) {
    if (!S.on) return;
    if (mode[0] != 'r' || strchr(mode, '+')) {
        char name[PATH_CAP + 2];
        snprintf(name, sizeof(name), "F%s", path);
        if (shgeti(S.seen, name) >= 0) { poison("a file is read and then written"); return; }
        shput(S.written, path, 1);
        return;
    }
    if (shgeti(S.written, path) >= 0) return;   /* its own */
    struct stat st;
    char w = what_is(path, &st);
    if (w == 'n') { record_probe(path); return; }
    if (w != 'f') { poison(path); return; }
    Ident now = ident_of(&st);
    bool is_new;
    Input *in = input_at('F', path, &is_new);
    if (!in) return;
    if (!is_new) {
        if (!same_ident(&in->id, &now)) poison("a file changed while it was read");
        return;
    }
    in->id = now;
    long long age = (long long)time(NULL) - now.ctime;
    in->fresh = age < FRESH_SECONDS;
    if (!digest_file(path, in->digest)) poison(path);
}

static void record_list(const char *path) {
    if (!S.on) return;
    struct stat st;
    if (what_is(path, &st) != 'd') { record_probe(path); return; }
    bool is_new;
    Input *in = input_at('L', path, &is_new);
    if (in && is_new && !digest_names(path, in->digest)) poison(path);
}

static void record_program(const char *path) {
    if (!S.on) return;
    struct stat st;
    if (what_is(path, &st) != 'f') { poison(path); return; }
    bool is_new;
    Input *in = input_at('I', path, &is_new);
    if (in) in->id = ident_of(&st);
}

#define LOCKED(call) do { pthread_mutex_lock(&s_lock); call; pthread_mutex_unlock(&s_lock); } while (0)
static void on_file(const char *path, const char *mode) { LOCKED(record_file(path, mode)); }
static void on_probe(const char *path) { LOCKED(record_probe(path)); }
static void on_list(const char *path) { LOCKED(record_list(path)); }
static void on_poison(const char *why) { LOCKED(poison(why)); }
static const IronIoRecorder k_recorder = { on_file, on_probe, on_list, on_poison };

/* The streams of a recorded run: written through at once, with a copy. */
static void add_text(int fd, const char *buf, size_t n) {
    if (!S.on || n == 0) return;
    size_t off = (size_t)arrlen(S.text);
    memcpy(arraddnptr(S.text, n), buf, n);
    ptrdiff_t k = arrlen(S.chunks);
    if (k > 0 && S.chunks[k - 1].fd == fd) S.chunks[k - 1].len += n;
    else arrput(S.chunks, ((Chunk){ fd, off, n }));
}

static void keep_text(int fd, const char *buf, size_t n) { LOCKED(add_text(fd, buf, n)); }

static bool write_all(int fd, const char *buf, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, buf, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        buf += w;
        n -= (size_t)w;
    }
    return true;
}

#ifdef __APPLE__
static int tee_write(void *cookie, const char *buf, int n) {
    int fd = (int)(intptr_t)cookie;
    keep_text(fd, buf, (size_t)n);
    return write_all(fd, buf, (size_t)n) ? n : -1;
}
static FILE *tee_open(int fd) { return funopen((void *)(intptr_t)fd, NULL, tee_write, NULL, NULL); }
#else
static ssize_t tee_write(void *cookie, const char *buf, size_t n) {
    int fd = (int)(intptr_t)cookie;
    keep_text(fd, buf, n);
    return write_all(fd, buf, n) ? (ssize_t)n : 0;
}
static FILE *tee_open(int fd) {
    return fopencookie((void *)(intptr_t)fd, "w", (cookie_io_functions_t){ .write = tee_write });
}
#endif

static bool start_recording(void) {
    fflush(stdout);
    fflush(stderr);
    FILE *out = tee_open(STDOUT_FILENO), *err = tee_open(STDERR_FILENO);
    if (!out || !err) {
        if (out) fclose(out);
        if (err) fclose(err);
        return false;
    }
    setvbuf(out, NULL, isatty(STDOUT_FILENO) ? _IOLBF : _IOFBF, BUFSIZ);
    setvbuf(err, NULL, _IONBF, 0);
    stdout = out;
    stderr = err;
    sh_new_strdup(S.seen);
    sh_new_strdup(S.written);
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_lock, &attr);
    pthread_mutexattr_destroy(&attr);
    S.on = true;
    S.since = iron_cc_now_ns();
    iron_io_recorder = &k_recorder;
    return true;
}

/* ── The command ──────────────────────────────────────────────────────── */

static bool in_list(const char *a, const char *const *list) {
    for (int i = 0; list[i]; i++) {
        size_t n = strlen(list[i]);
        if (list[i][n - 1] == '=' ? strncmp(a, list[i], n) == 0 : strcmp(a, list[i]) == 0) return true;
    }
    return false;
}

/* The flags a kept result covers: what they change is in the program, the
 * diagnostics or the exit status and nowhere else, and what they name is
 * read through the recorder. Any other flag runs the command in full. */
static const char *const k_flags[] = {
    "--packed-source", "--borrow-check", "--borrow-check=", "--no-borrow-check",
    "--borrow-check-path=", "--borrow-cache-dir=", "--result-cache-dir=", "--borrow-changed=",
    "--borrow-vouch-reasons=", "--borrow-ratchet=", "--borrow-contract=", "--borrow-contract-path=",
    "--borrow-contract-files", "--caps=", "--caps-path=", "--warnings-as-errors",
    "--no-warnings-as-errors", "--elide-checks", "--no-elide-checks", "--strict-v3",
    "--no-strict-v3", "--dev", NULL
};
static const char *const k_build_flags[] = {
    "--release", "--offline", "--borrow-audit", "--no-optimize", "--simd=", "--check-overflow",
    "--no-check-overflow", NULL
};
static const char *const k_test_flags[] = {
    "--offline", "--check-overflow", "--no-check-overflow", NULL
};

static bool is_set(const char *name) {
    const char *e = getenv(name);
    return e && *e;
}

/* The C compiler's flags a build takes from the environment are kept to
 * those that name no file it would not list among what it read (a profile,
 * a plugin, a response file, a sanitizer's list). */
static bool c_flags_listed(const char *name) {
    const char *e = getenv(name);
    for (e = e ? e : ""; *(e += strspn(e, " \t"));) {
        size_t n = strcspn(e, " \t");
        char flag[64];
        snprintf(flag, sizeof(flag), "%.*s", (int)(n < sizeof(flag) ? n : sizeof(flag) - 1), e);
        bool ok = flag[0] == '-' && flag[1] && flag[2] &&
                  (strchr("DUOIL", flag[1]) || (flag[1] == 'W' && !strchr(flag, ',')) ||
                   strncmp(flag, "-std=", 5) == 0 ||
                   (strchr("fm", flag[1]) && !strchr(flag, '=') && !strstr(flag, "profile")));
        if (!ok) return false;
        e += n;
    }
    return true;
}

/* Whether the command's result can be kept; finds the directory and the
 * program, and adds the arguments that count to `c`. */
static bool command(int argc, char **argv, IlspSha256Ctx *c) {
    if (argc < 3) return false;
    if (strcmp(argv[1], "check") == 0) S.cmd = CMD_CHECK;
    else if (strcmp(argv[1], "build") == 0) S.cmd = CMD_BUILD;
    else if (strcmp(argv[1], "test") == 0) S.cmd = CMD_TEST;
    else return false;
#ifndef __linux__
    if (S.cmd != CMD_CHECK) return false;
#endif
    if (S.cmd != CMD_CHECK &&
        (!iron_cc_cache_enabled() || !c_flags_listed("IRON_CFLAGS") || !c_flags_listed("IRON_CC_FLAGS") ||
         is_set("CCC_OVERRIDE_OPTIONS") || is_set("LD_PRELOAD") || is_set("LD_AUDIT"))) return false;
    const char *source = NULL, *dir = NULL;
    h_str(c, argv[1]);
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') {
            if (source) {
                if (S.cmd == CMD_TEST) continue;   /* which tests to run */
                return false;
            }
            size_t n = strlen(a);
            if (n < 6 || strcmp(a + n - 5, ".iron") != 0) return false;
            source = a;
        } else if (strcmp(a, "--") == 0) {
            if (S.cmd != CMD_TEST) return false;
            break;
        } else if (strcmp(a, "--package-root") == 0 ||
                   (S.cmd == CMD_BUILD && (strcmp(a, "--output") == 0 || strcmp(a, "-o") == 0 ||
                                           strcmp(a, "--simd") == 0 ||
                                           strcmp(a, "--target-cpu") == 0))) {
            if (i + 1 >= argc) return false;
            h_str(c, a);
            const char *v = argv[++i];
            if (strcmp(a, "--output") == 0 || strcmp(a, "-o") == 0) S.output = v;
            /* `native` is whatever processor this is. */
            if (strcmp(a, "--target-cpu") == 0 && strcmp(v, "native") == 0) return false;
            a = v;
        } else if (in_list(a, k_flags) ||
                   (S.cmd == CMD_TEST && in_list(a, k_test_flags)) ||
                   (S.cmd == CMD_BUILD &&
                    (in_list(a, k_build_flags) ||
                     ((a[1] == 'l' || a[1] == 'L') && a[2] != '\0')))) {
            if (strncmp(a, "--result-cache-dir=", 19) == 0) dir = a + 19;
        } else {
            return false;
        }
        h_str(c, a);
    }
    if (!source || !dir || !*dir || (S.cmd == CMD_BUILD && !S.output)) return false;
    return snprintf(S.dir, sizeof(S.dir), "%s", dir) < (int)sizeof(S.dir);
}

/* This compiler: the file the process runs. */
static bool self(char *buf, size_t cap) {
#ifdef __APPLE__
    uint32_t size = (uint32_t)cap;
    char raw[PATH_MAX], real[PATH_MAX];
    if (size > sizeof(raw)) size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, real)) return false;
    return snprintf(buf, cap, "%s", real) < (int)cap;
#else
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if (n <= 0) return false;
    buf[n] = '\0';
    return true;
#endif
}

static bool h_ident(IlspSha256Ctx *c, const char *path) {
    struct stat st;
    if (what_is(path, &st) != 'f') return false;
    Ident id = ident_of(&st);
    h_str(c, path);
    h_int(c, id.size); h_int(c, id.mtime); h_int(c, id.mtime_ns);
    h_int(c, id.ctime); h_int(c, id.ctime_ns); h_int(c, id.ino);
    return true;
}

static bool set_off(const char *name) {
    const char *e = getenv(name);
    return e && *e && strcmp(e, "0") != 0;
}

/* The libraries this process runs on: a constant folded with another
 * version of the C library's `pow` can be another constant. */
#ifdef __APPLE__
static void h_system(IlspSha256Ctx *c) {
    struct utsname u;
    if (uname(&u) == 0) { h_str(c, u.release); h_str(c, u.version); h_str(c, u.machine); }
}
#else
static int h_library(struct dl_phdr_info *info, size_t size, void *c) {
    (void)size;
    if (info->dlpi_name && info->dlpi_name[0]) h_ident(c, info->dlpi_name);
    return 0;
}
static void h_system(IlspSha256Ctx *c) { dl_iterate_phdr(h_library, c); }
#endif

/* The key: the compiler, the command, where it runs and the environment. */
static bool make_key(int argc, char **argv) {
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    h_str(&c, MAGIC);
    h_str(&c, IRON_VERSION_STRING);
    char path[PATH_MAX];
    if (!self(path, sizeof(path)) || !h_ident(&c, path)) return false;
    h_system(&c);
    if (!command(argc, argv, &c)) return false;
    if (!getcwd(path, sizeof(path))) return false;
    h_str(&c, "--where--");
    h_str(&c, path);
    mode_t mask = umask(0);
    umask(mask);
    h_int(&c, (long long)mask);
    /* Diagnostics have colours on a terminal. */
    h_int(&c, isatty(STDOUT_FILENO));
    h_int(&c, isatty(STDERR_FILENO));
    h_str(&c, "--env--");
    char **env = NULL;
    for (char **e = environ; *e; e++)
        if (strncmp(*e, "_=", 2) != 0 && strncmp(*e, "SHLVL=", 6) != 0 &&
            strncmp(*e, "OLDPWD=", 7) != 0)
            arrput(env, *e);
    if (arrlen(env) > 1) qsort(env, (size_t)arrlen(env), sizeof(*env), cmp_str);
    for (ptrdiff_t i = 0; i < arrlen(env); i++) h_str(&c, env[i]);
    arrfree(env);
    uint8_t d[32];
    ilsp_sha256_final(&c, d);
    ilsp_sha256_hex(d, S.key);
    return true;
}

/* ── Entries ──────────────────────────────────────────────────────────── */

static bool entry_path(char *out, size_t cap, const char *ext) {
    return snprintf(out, cap, "%s/%s%s", S.dir, S.key, ext) < (int)cap;
}

static bool from_hex(const char *s, uint8_t out[32]) {
    for (int i = 0; i < 64; i++) {
        const char *digits = "0123456789abcdef", *p = s[i] ? strchr(digits, s[i]) : NULL;
        if (!p) return false;
        uint8_t v = (uint8_t)(p - digits);
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return true;
}

/* The next line of [*p, end), its newline replaced by a NUL. */
static char *next_line(char **p, char *end) {
    char *line = *p, *nl = line < end ? memchr(line, '\n', (size_t)(end - line)) : NULL;
    if (!nl) return NULL;
    *nl = '\0';
    *p = nl + 1;
    return line;
}

static bool digest_is(const char *hex, const uint8_t got[32]) {
    uint8_t want[32];
    return from_hex(hex, want) && memcmp(want, got, 32) == 0;
}

/* Whether a command's answer is what it was. */
static bool same_answer(const char *hex, char *const *args) {
    char *text = ask(args);
    if (!text) return false;
    uint8_t d[32];
    ilsp_sha256((const uint8_t *)text, strlen(text), d);
    free(text);
    return digest_is(hex, d);
}

/* Reads the entry and checks every line of it. The text to print is given
 * in `chunks`, which point into the entry's bytes, *entry (malloc'd). */
static bool verify_entry(char **entry, Chunk **chunks, char *why, size_t why_cap) {
    char path[PATH_CAP];
    if (!entry_path(path, sizeof(path), ".r")) return false;
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(why, why_cap, "no entry"); return false; }
    char *text = NULL;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) memcpy(arraddnptr(text, got), buf, got);
    bool ok = !ferror(f);
    fclose(f);
    size_t len = (size_t)arrlen(text);
    char *base = malloc(len + 1);
    if (base && len) memcpy(base, text, len);
    arrfree(text);
    if (!base) return false;
    *entry = base;
    base[len] = '\0';
    snprintf(why, why_cap, "a damaged entry");
    /* "end <64>\n" closes it, over everything before. */
    const size_t tail = 4 + 64 + 1;
    if (!ok || len < tail || memcmp(base + len - tail, "end ", 4) != 0 || base[len - 1] != '\n') return false;
    uint8_t d[32];
    ilsp_sha256((const uint8_t *)base, len - tail, d);
    if (!digest_is(base + len - tail + 4, d)) return false;

    char *p = base, *end = base + len - tail;
    char *line = next_line(&p, end);
    if (!line || strcmp(line, MAGIC) != 0) return false;
    while ((line = next_line(&p, end)) != NULL) {
        size_t n = strlen(line);
        struct stat st;
        if (n < 3 || line[1] != ' ') return false;
        char *a = line + 2;
        switch (line[0]) {
        case 'F': case 'L': case 'O': {
            if (n < 2 + 64 + 2) return false;
            const char *file = a + 65;
            if (line[0] == 'O' && S.cmd == CMD_TEST) file = S.program;
            snprintf(why, why_cap, "%s", file);
            if (what_is(file, &st) != (line[0] == 'L' ? 'd' : 'f')) return false;
            if (line[0] == 'O' && !(st.st_mode & S_IXUSR)) return false;
            if (!(line[0] == 'L' ? digest_names(file, d) : digest_file(file, d))) return false;
            if (!digest_is(a, d)) return false;
            break;
        }
        case 'N':
            snprintf(why, why_cap, "%s", a);
            if (what_is(a, &st) != 'n') return false;
            break;
        case 'E':
            snprintf(why, why_cap, "%s", a + 2);
            if (n < 5 || what_is(a + 2, &st) != a[0]) return false;
            break;
        case 'I': {
            Ident id;
            int at = 0;
            if (sscanf(a, "%lld %lld.%lld %lld.%lld %lld %n", &id.size, &id.mtime, &id.mtime_ns,
                       &id.ctime, &id.ctime_ns, &id.ino, &at) != 6 || !at) return false;
            snprintf(why, why_cap, "%s", a + at);
            if (what_is(a + at, &st) != 'f') return false;
            Ident now = ident_of(&st);
            if (!same_ident(&id, &now)) return false;
            break;
        }
        case 'C': {
            int count = n > 2 + 65 ? atoi(a + 65) : 0;
            if (count < 1 || count > 1000) return false;
            char **args = calloc((size_t)count + 1, sizeof(*args));
            for (int i = 0; args && i < count; i++)
                if (!(args[i] = next_line(&p, end))) { free(args); return false; }
            bool same = args && same_answer(a, args);
            free(args);
            snprintf(why, why_cap, "the C compiler's commands");
            if (!same) return false;
            break;
        }
        case 'T': {
            int fd = a[0] - '0';
            size_t count = (size_t)strtoull(a + 1, NULL, 10);
            if ((fd != 1 && fd != 2) || count > (size_t)(end - p)) return false;
            arrput(*chunks, ((Chunk){ fd, (size_t)(p - base), count }));
            p += count;
            break;
        }
        default:
            return false;
        }
    }
    return p == end;
}

/* Nothing recorded has changed since it was read. */
static bool inputs_hold(const char **why) {
    for (ptrdiff_t i = 0; i < arrlen(S.inputs); i++) {
        const Input *in = &S.inputs[i];
        struct stat st;
        uint8_t d[32];
        *why = in->path;
        if (in->kind == 'C') continue;
        char w = what_is(in->path, &st);
        Ident now = w == 'n' || !w ? (Ident){ 0 } : ident_of(&st);
        switch (in->kind) {
        case 'F':
            if (w != 'f' || !same_ident(&in->id, &now)) return false;
            if (in->fresh && (!digest_file(in->path, d) || memcmp(d, in->digest, 32) != 0)) return false;
            break;
        case 'I': if (w != 'f' || !same_ident(&in->id, &now)) return false; break;
        case 'N': if (w != 'n') return false; break;
        case 'E': if (w != in->what) return false; break;
        default:
            if (w != 'd' || !digest_names(in->path, d) || memcmp(d, in->digest, 32) != 0) return false;
        }
    }
    return true;
}

static int mkdir_p(const char *path) {
    char buf[PATH_CAP];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return -1;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return mkdir(buf, 0755) != 0 && errno != EEXIST ? -1 : 0;
}

typedef struct { char *name; long long used; } Kept;

static int newest_first(const void *a, const void *b) {
    long long x = ((const Kept *)a)->used, y = ((const Kept *)b)->used;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* Keeps the entries used last, and removes what a killed process left. */
static void prune(void) {
    DIR *d = opendir(S.dir);
    if (!d) return;
    Kept *kept[2] = { NULL, NULL };
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char path[PATH_CAP];
        struct stat st;
        if (snprintf(path, sizeof(path), "%s/%s", S.dir, e->d_name) >= (int)sizeof(path) ||
            what_is(path, &st) != 'f') continue;
        size_t n = strlen(e->d_name);
        bool bin = n == 68 && strcmp(e->d_name + 64, ".bin") == 0;
        if (bin || (n == 66 && strcmp(e->d_name + 64, ".r") == 0)) {
            Kept k = { strdup(path), (long long)ST_MTIM(st).tv_sec * 1000 + ST_MTIM(st).tv_nsec / 1000000 };
            arrput(kept[bin], k);
        } else if ((strncmp(e->d_name, "tmp-", 4) == 0 || strncmp(e->d_name, "run-", 4) == 0) &&
                   time(NULL) - st.st_mtime > 24 * 3600) {
            unlink(path);
        }
    }
    closedir(d);
    for (int b = 0; b < 2; b++) {
        if (arrlen(kept[b]) > 1) qsort(kept[b], (size_t)arrlen(kept[b]), sizeof(Kept), newest_first);
        for (ptrdiff_t i = 0; i < arrlen(kept[b]); i++) {
            if (i >= (b ? KEEP_PROGRAMS : KEEP_ENTRIES)) unlink(kept[b][i].name);
            free(kept[b][i].name);
        }
        arrfree(kept[b]);
    }
}

/* Writes the entry of the recorded run. `made` is the program it made. */
static bool write_entry(const char *made, const uint8_t made_digest[32]) {
    char tmp[PATH_CAP], path[PATH_CAP];
    if (snprintf(tmp, sizeof(tmp), "%s/tmp-%ld.r", S.dir, (long)getpid()) >= (int)sizeof(tmp) ||
        !entry_path(path, sizeof(path), ".r")) return false;
    char *text = NULL;
    size_t size = 0;
    FILE *m = open_memstream(&text, &size);
    if (!m) return false;
    char hex[65];
    fprintf(m, "%s\n", MAGIC);
    for (ptrdiff_t i = 0; i < arrlen(S.inputs); i++) {
        const Input *in = &S.inputs[i];
        ilsp_sha256_hex(in->digest, hex);
        switch (in->kind) {
        case 'F': case 'L': fprintf(m, "%c %s %s\n", in->kind, hex, in->path); break;
        case 'N': fprintf(m, "N %s\n", in->path); break;
        case 'E': fprintf(m, "E %c %s\n", in->what, in->path); break;
        case 'I':
            fprintf(m, "I %lld %lld.%lld %lld.%lld %lld %s\n", in->id.size, in->id.mtime,
                    in->id.mtime_ns, in->id.ctime, in->id.ctime_ns, in->id.ino, in->path);
            break;
        default:
            fprintf(m, "C %s %d\n", hex, (int)arrlen(in->args));
            for (ptrdiff_t k = 0; k < arrlen(in->args); k++) fprintf(m, "%s\n", in->args[k]);
        }
    }
    if (made) {
        ilsp_sha256_hex(made_digest, hex);
        fprintf(m, "O %s %s\n", hex, made);
    }
    for (ptrdiff_t i = 0; i < arrlen(S.chunks); i++) {
        fprintf(m, "T %d%zu\n", S.chunks[i].fd, S.chunks[i].len);
        fwrite(S.text + S.chunks[i].off, 1, S.chunks[i].len, m);
    }
    bool ok = fclose(m) == 0 && text;
    if (ok) {
        uint8_t d[32];
        ilsp_sha256((const uint8_t *)text, size, d);
        ilsp_sha256_hex(d, hex);
        FILE *f = fopen(tmp, "wb");
        ok = f && fwrite(text, 1, size, f) == size && fprintf(f, "end %s\n", hex) > 0;
        if (f && fclose(f) != 0) ok = false;
        if (ok) ok = rename(tmp, path) == 0;
        if (!ok) unlink(tmp);
    }
    free(text);
    return ok;
}

static bool copy_program(const char *from, const char *to) {
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    static char buf[1 << 16];
    size_t n;
    bool ok = in && out;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) { ok = ok && !ferror(in); fclose(in); }
    if (out && fclose(out) != 0) ok = false;
    return ok && chmod(to, 0755) == 0;
}

static void finish(const char *program) {
    const char *why = NULL;
    const char *made = S.cmd == CMD_CHECK ? NULL : program;
    if (made && !S.linked) { poison("the program was not linked by a recorded command"); return; }
    if (S.cmd == CMD_BUILD) {
        /* A build without a record removes one an earlier build left. */
        char record[PATH_CAP];
        snprintf(record, sizeof(record), "%s.manifest.json", made);
        record_probe(record);
        if (!S.on) return;
    }
    if (!inputs_hold(&why)) { poison(why); return; }
    for (ptrdiff_t i = 0; i < shlen(S.written); i++) {
        struct stat st;
        if (what_is(S.written[i].key, &st) != 'n') { poison("the command wrote a file"); return; }
    }
    fflush(stdout);   /* what is still in a buffer has been printed */
    fflush(stderr);
    stop_recording();
    bool ok = mkdir_p(S.dir) == 0;
    char tmp[PATH_CAP], bin[PATH_CAP];
    if (ok && S.cmd == CMD_TEST) {
        ok = snprintf(tmp, sizeof(tmp), "%s/tmp-%ld.bin", S.dir, (long)getpid()) < (int)sizeof(tmp) &&
             entry_path(bin, sizeof(bin), ".bin") && copy_program(made, tmp) && rename(tmp, bin) == 0;
        if (!ok) unlink(tmp);
    }
    if (ok) ok = write_entry(S.cmd == CMD_TEST ? "tests" : made, S.made);
    note(ok ? "kept" : "not kept", ok ? NULL : S.dir);
    if (ok) prune();
    free_inputs();
    arrfree(S.text);
    arrfree(S.chunks);
}

/* ── The interface ────────────────────────────────────────────────────── */

bool iron_result_cache_begin(int argc, char **argv, int *status) {
    S.trace = set_off("IRON_RESULT_CACHE_TRACE");
    if (set_off("IRON_NO_CACHE") || set_off("IRON_NO_C_CACHE")) return false;
    /* A test runner that asks for the build's key wants the build. */
    if (set_off("IRON_BUILD_KEY_FILE")) return false;
    if (!make_key(argc, argv)) return false;
    char bin[PATH_CAP], why[PATH_CAP + 100] = "";
    char *entry = NULL;
    Chunk *chunks = NULL;
    bool hit = true;
    if (S.cmd == CMD_TEST) {
        /* The program under a name of this process: another one that stores
         * or removes entries does not touch it while the tests run. */
        hit = entry_path(bin, sizeof(bin), ".bin") &&
              snprintf(S.program, sizeof(S.program), "%s/run-%ld.bin", S.dir, (long)getpid()) <
                  (int)sizeof(S.program);
        if (hit) {
            unlink(S.program);
            hit = link(bin, S.program) == 0;
        }
        if (!hit) snprintf(why, sizeof(why), "no entry");
    }
    if (hit) hit = verify_entry(&entry, &chunks, why, sizeof(why));
    if (hit) {
        note("used", NULL);
        fflush(stdout);
        fflush(stderr);
        for (ptrdiff_t i = 0; i < arrlen(chunks); i++)
            write_all(chunks[i].fd, entry + chunks[i].off, chunks[i].len);
        char path[PATH_CAP];
        if (entry_path(path, sizeof(path), ".r")) utimes(path, NULL);
        if (S.cmd == CMD_TEST) utimes(bin, NULL);
    } else {
        note("run", why);
        if (S.program[0]) unlink(S.program);
        S.program[0] = '\0';
        start_recording();
    }
    free(entry);
    arrfree(chunks);
    *status = 0;
    return hit && S.cmd != CMD_TEST;
}

void iron_result_cache_end(int status) {
    if (!S.on) return;
    if (status != 0) poison("the command failed");
    else if (S.cmd == CMD_TEST) poison("no test program");
    else finish(S.output);
}

bool iron_result_cache_recording(void) { return S.on; }

const char *iron_result_cache_test_program(void) { return S.program[0] ? S.program : NULL; }

void iron_result_cache_keep_test_program(const char *path) {
    if (S.on) finish(path);
}

/* ── What the C compiler and the linker read ──────────────────────────── */

/* What a finished program read is looked at after the fact: it has to have
 * been as it is since before the command began. */
static bool settled(const char *path) {
    if (!iron_cc_unchanged_since(path, S.since)) {
        poison("a file changed while it was read");
        return false;
    }
    return true;
}

static void record_dep(const char *path) {
    if (settled(path)) record_file(path, "rb");
}

/* The quoted words of the driver's commands, one list; a word that starts a
 * command is a program it runs. */
static char **driver_words(const char *text, char ***programs) {
    char **words = NULL;
    for (const char *line = text; *line;) {
        const char *nl = strchr(line, '\n');
        const char *stop = nl ? nl : line + strlen(line);
        bool first = true;
        for (const char *p = line; line[0] == ' ' && p < stop;) {
            if (*p != '"') { p++; continue; }
            char *w = malloc((size_t)(stop - p) + 1);
            size_t n = 0;
            if (!w) break;
            for (p++; p < stop && *p != '"'; p++) {
                if (*p == '\\' && p + 1 < stop) p++;
                w[n++] = *p;
            }
            w[n] = '\0';
            p++;
            if (first) arrput(*programs, strdup(w));
            first = false;
            arrput(words, w);
        }
        line = nl ? nl + 1 : stop;
    }
    return words;
}

static bool under(const char *path, const char *dir) {
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    return strncmp(path, dir, n) == 0 && path[n] == '/';
}

/* Whether a header `name` is there, in every directory of the include path.
 * One that is there and was not read was passed over, if it was there when
 * the compiler looked. */
static void record_name(char **dirs, const char *name) {
    char path[PATH_CAP];
    for (ptrdiff_t i = 0; i < arrlen(dirs) && S.on; i++) {
        struct stat st;
        if (snprintf(path, sizeof(path), "%s/%s", dirs[i], name) >= (int)sizeof(path)) {
            poison("a path that is too long");
            return;
        }
        if (what_is(path, &st) == 'n' || settled(path)) record_probe(path);
    }
}

/* The headers a C file asks for with __has_include or __has_include_next
 * and may do without: those that are not there are in no dependency list.
 * glibc has a macro of its own over it, whose uses look the same. */
static void record_questions(char **dirs, const char *file) {
    FILE *f = fopen(file, "rb");
    if (!f) { poison(file); return; }
    char *text = NULL, buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) memcpy(arraddnptr(text, got), buf, got);
    fclose(f);
    arrput(text, '\0');
    static const char ask_for[] = "has_include";
    for (char *p = text; S.on && (p = strstr(p, ask_for)) != NULL;) {
        p += sizeof(ask_for) - 1;
        const char *word = p;
        if (strncmp(p, "_next", 5) == 0) p += 5;
        p += strspn(p, " \t");
        if (*p != '(') continue;   /* `#ifdef __has_include`, or another name */
        p += 1 + strspn(p + 1, " \t");
        if (*p == '<' || *p == '"') {
            char *stop = strpbrk(p + 1, ">\"\n");
            if (!stop || *stop == '\n') continue;
            *stop = '\0';
            record_name(dirs, p + 1);
            p = stop + 1;
        } else {
            const char *line = word;
            while (line > text && line[-1] != '\n') line--;
            line += strspn(line, " \t");
            if (*line == '#') line += 1 + strspn(line + 1, " \t");
            if (strncmp(line, "define", 6) != 0) poison("a header is asked for by a computed name");
        }
    }
    arrfree(text);
}

/* A header is the first of its name along the include path, a library along
 * the library path. For each that was read, where else the name is, and
 * where it is not, are inputs like any other. */
static void record_shadows(char **words, char **headers) {
    char **dirs = NULL, **own = NULL, **libdirs = NULL;
    /* -I is searched before the system's directories, whatever the order. */
    for (ptrdiff_t i = 0; i < arrlen(words); i++) {
        if (strcmp(words[i], "-I") == 0 && i + 1 < arrlen(words)) arrput(own, words[++i]);
        else if (strncmp(words[i], "-I", 2) == 0) arrput(own, words[i] + 2);
    }
    for (ptrdiff_t i = 0; i < arrlen(own); i++) arrput(dirs, own[i]);
    for (ptrdiff_t i = 0; i < arrlen(words); i++) {
        const char *w = words[i];
        bool next = i + 1 < arrlen(words);
        if (next && (strcmp(w, "-internal-isystem") == 0 || strcmp(w, "-isystem") == 0 ||
                     strcmp(w, "-internal-externc-isystem") == 0 || strcmp(w, "-c-isystem") == 0 ||
                     strcmp(w, "-iquote") == 0 || strcmp(w, "-idirafter") == 0)) arrput(dirs, words[++i]);
        else if (strncmp(w, "-L", 2) == 0 && w[2]) arrput(libdirs, words[i] + 2);
    }
    char path[PATH_CAP];
    for (ptrdiff_t h = 0; h < arrlen(headers) && S.on; h++) {
        /* `#include "x.h"` looks beside the file that says it first. */
        for (ptrdiff_t i = 0; i < arrlen(own); i++) {
            if (!under(headers[h], own[i])) continue;
            snprintf(path, sizeof(path), "%.*s", (int)(strrchr(headers[h], '/') - headers[h]), headers[h]);
            record_list(path);
            break;
        }
        for (ptrdiff_t k = 0; k < arrlen(dirs); k++)
            if (under(headers[h], dirs[k])) record_name(dirs, headers[h] + strlen(dirs[k]) + 1);
        if (S.on) record_questions(dirs, headers[h]);
    }
    for (ptrdiff_t i = 0; i < arrlen(words) && S.on; i++) {
        const char *w = words[i];
        if (strncmp(w, "-l", 2) != 0 || !w[2]) continue;
        if (w[2] == ':') { poison("a library named by its file"); break; }
        bool found = false;
        for (ptrdiff_t k = 0; k < arrlen(libdirs) && !found; k++) {
            for (int e = 0; e < 2 && !found && S.on; e++) {
                struct stat st;
                snprintf(path, sizeof(path), "%s/lib%s.%s", libdirs[k], w + 2, e ? "a" : "so");
                found = what_is(path, &st) != 'n';
                record_probe(path);
            }
        }
    }
    arrfree(dirs);
    arrfree(own);
    arrfree(libdirs);
}

static char **s_headers;
static void keep_header(const char *path) {
    /* The units of one program read the same headers. */
    for (ptrdiff_t i = 0; i < arrlen(s_headers); i++)
        if (strcmp(s_headers[i], path) == 0) return;
    record_dep(path);
    arrput(s_headers, strdup(path));
}

/* The linker's dependency file: `out: \` and one path on each line after
 * it, up to the first empty line. */
static bool record_link_inputs(const char *depfile, const char *output, const IronCcUnit *units, int n) {
    FILE *f = fopen(depfile, "r");
    if (!f) return false;
    char line[PATH_CAP];
    int read = 0;
    bool ok = fgets(line, sizeof(line), f) != NULL;
    while (ok && S.on && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n') { ok = false; break; }
        line[--len] = '\0';
        if (len == 0) break;
        if (len > 2 && strcmp(line + len - 2, " \\") == 0) line[len -= 2] = '\0';
        char *p = line + strspn(line, " ");
        /* An escaped name is one this reader does not take apart. */
        if (strchr(p, '\\') || strchr(p, ' ') || strchr(p, '$')) { ok = false; break; }
        read++;
        bool mine = strcmp(p, output) == 0;
        for (int i = 0; i < n && !mine; i++) mine = strcmp(p, units[i].obj) == 0;
        /* An object comes from its own inputs, recorded already. */
        if (!mine) record_dep(p);
    }
    fclose(f);
    return ok && read > n;
}

void iron_result_cache_linked(const char *clang, const char *const *argv, int argc,
                              const char *output, const IronCcUnit *units, int n,
                              const char *depfile) {
    if (!S.on) return;
    if (settled(clang)) record_program(clang);
    if (!S.on) return;
    if (!digest_file(output, S.made)) { poison("the program cannot be read"); return; }
    if (!iron_cc_cache_inputs(units, n, keep_header)) poison("the inputs of an object are not known");
    if (S.on && !record_link_inputs(depfile, output, units, n)) poison("the linker's inputs are not known");
    /* The driver's own choices (which system compiler's files, which
     * directories, which linker, a configuration file) are asked for with
     * the flags of this command and an empty source. */
    char **args = NULL, **programs = NULL;
    bool flags = true;
    for (int i = 0; i < argc && S.on; i++) {
        if (flags && strcmp(argv[i], "-o") == 0) {
            static const char *const middle[] = { "-###", "-o", "a.out", "-x", "c", "/dev/null",
                                                  "-x", "none" };
            for (size_t k = 0; k < sizeof(middle) / sizeof(middle[0]); k++) arrput(args, strdup(middle[k]));
            flags = false;
            i++;
        } else if (flags || argv[i][0] == '-') {
            if (strchr(argv[i], '\n')) poison("an argument with a line break");
            else arrput(args, strdup(argv[i]));
        }
    }
    if (S.on && !flags) {
        arrput(args, NULL);
        char *text = ask(args);
        (void)arrpop(args);
        if (!text) {
            poison("the C compiler does not say what it runs");
        } else {
            char **words = driver_words(text, &programs);
            if (strstr(text, "Configuration file:")) poison("the C compiler has a configuration file");
            if (arrlen(programs) != 2) poison("the C compiler runs more than a compiler and a linker");
            for (ptrdiff_t i = 0; i < arrlen(programs) && S.on; i++)
                if (settled(programs[i])) record_program(programs[i]);
            record_shadows(words, s_headers);
            free_strings(words);
            free_strings(programs);
            if (S.on) {
                Input in;
                memset(&in, 0, sizeof(in));
                in.kind = 'C';
                in.path = strdup("the C compiler's commands");
                ilsp_sha256((const uint8_t *)text, strlen(text), in.digest);
                in.args = args;
                args = NULL;
                arrput(S.inputs, in);
                S.linked = true;
            }
            free(text);
        }
    }
    free_strings(args);
    free_strings(s_headers);
    s_headers = NULL;
}

#endif /* RESULT_CACHE */
