#include "cli/test_runner.h"
#include "cli/build.h"
#include "cli/diag_report.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include "util/os.h"
#ifdef _WIN32
  #include <process.h>
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <sys/wait.h>
  #include <spawn.h>
#endif
#include "cli/result_cache.h"
#include "util/io_record.h"   /* last: what is read here is recorded */

#ifndef _WIN32
extern char **environ;
#endif

/* ── ANSI color helpers (gated by isatty) ────────────────────────────────── */

#define COL_RED    "\033[31m"
#define COL_GREEN  "\033[32m"
#define COL_BLUE   "\033[34m"
#define COL_RESET  "\033[0m"

static int use_color = -1; /* -1 = uninitialised */

static void init_color(void) {
    if (use_color == -1) {
        use_color = isatty(STDOUT_FILENO) ? 1 : 0;
    }
}

static const char *color(const char *code) {
    return use_color ? code : "";
}

/* ── Simple dynamic array of strings ─────────────────────────────────────── */

typedef struct {
    char **items;
    int    count;
    int    capacity;
} StrVec;

static void strvec_push(StrVec *v, char *s) {
    if (v->count == v->capacity) {
        int new_cap = v->capacity == 0 ? 8 : v->capacity * 2;
        char **new_items = (char **)realloc(v->items,
                                            (size_t)new_cap * sizeof(char *));
        if (!new_items) return;
        v->items    = new_items;
        v->capacity = new_cap;
    }
    v->items[v->count++] = s;
}

static void strvec_free(StrVec *v) {
    for (int i = 0; i < v->count; i++) {
        free(v->items[i]);
    }
    free(v->items);
    v->items    = NULL;
    v->count    = 0;
    v->capacity = 0;
}

/* ── Compare function for qsort (alphabetical) ───────────────────────────── */

static int str_compare(const void *a, const void *b) {
    return strcmp(*(const char **)a, *(const char **)b);
}

/* ── Execute a binary and return its exit code ───────────────────────────── */

static int run_binary(const char *path) {
#ifdef _WIN32
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "\"%s\"", path);
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
#else
    const char *argv[] = { path, NULL };
    pid_t pid;
    int status = posix_spawn(&pid, path, NULL, NULL,
                              (char *const *)argv, environ);
    if (status != 0) {
        return -1;
    }
    int wstatus;
    if (waitpid(pid, &wstatus, 0) < 0) {
        return -1;
    }
    if (WIFEXITED(wstatus)) {
        return WEXITSTATUS(wstatus);
    }
    return -1;
#endif
}

/* Whether the file declares `func main(` at the start of a line. */
bool iron_file_defines_main(const char *path) {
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

/* ── iron_test ───────────────────────────────────────────────────────────── */

int iron_test(const char *dir_path, bool dev) {
    init_color();

    if (!dir_path) dir_path = ".";

    /* 1. Open directory and collect test_*.iron files */
    DIR *d = opendir(dir_path);
    if (!d) {
        fprintf(stderr, "iron test: cannot open directory '%s': %s\n",
                dir_path, strerror(errno));
        return 1;
    }

    StrVec test_files = { NULL, 0, 0 };

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        const char *name = entry->d_name;
        /* Match files starting with "test_" and ending with ".iron" */
        if (strncmp(name, "test_", 5) != 0) continue;
        size_t nlen = strlen(name);
        if (nlen <= 5) continue;
        if (strcmp(name + nlen - 5, ".iron") != 0) continue;


        /* Build full path: dir_path + "/" + name */
        size_t dir_len  = strlen(dir_path);
        size_t name_len = nlen;
        char *full_path = (char *)malloc(dir_len + 1 + name_len + 1);
        if (!full_path) continue;
        memcpy(full_path, dir_path, dir_len);
        full_path[dir_len] = '/';
        memcpy(full_path + dir_len + 1, name, name_len + 1);

        /* A standalone test is a program with its own main; a file of
         * `test` blocks is run by iron_test_file instead. */
        if (!iron_file_defines_main(full_path)) { free(full_path); continue; }
        strvec_push(&test_files, full_path);
    }
    closedir(d);

    if (test_files.count == 0) {
        fprintf(stdout, "iron test: no test_*.iron files found in '%s'\n",
                dir_path);
        strvec_free(&test_files);
        return 0;
    }

    /* 2. Sort alphabetically for deterministic order */
    qsort(test_files.items, (size_t)test_files.count,
          sizeof(char *), str_compare);

    /* 3. Run each test */
    int pass_count = 0;
    int fail_count = 0;

    for (int i = 0; i < test_files.count; i++) {
        const char *file_path = test_files.items[i];

        /* Extract filename for display */
        const char *display_name = strrchr(file_path, '/');
        display_name = display_name ? display_name + 1 : file_path;

        printf("%s[RUN ]%s %s\n",
               color(COL_BLUE), color(COL_RESET), display_name);
        fflush(stdout);

        /* Build a temp binary path */
        char tmp_binary[512];
        const char *tmpdir = getenv("TMPDIR");
#ifdef _WIN32
        if (!tmpdir || !*tmpdir) tmpdir = getenv("TEMP");
        if (!tmpdir || !*tmpdir) tmpdir = getenv("TMP");
        if (!tmpdir || !*tmpdir) tmpdir = ".";
        snprintf(tmp_binary, sizeof(tmp_binary), "%s\\iron_test_%d_%d.exe",
                 tmpdir, (int)getpid(), i);
#else
        if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
        snprintf(tmp_binary, sizeof(tmp_binary), "%s/iron_test_%d_%d",
                 tmpdir, (int)getpid(), i);
#endif

        /* Compile the test file */
        IronBuildOpts opts = {
            .verbose      = false,
            .debug_build  = false,
            .run_after    = false,
            .run_args     = NULL,
            .run_arg_count = 0,
            .quiet        = true,
            .dev          = dev,
            .borrow_audit = true
        };
        int build_ret = iron_build(file_path, tmp_binary, opts);

        if (build_ret != 0) {
            printf("%s[FAIL]%s %s (compilation error)\n",
                   color(COL_RED), color(COL_RESET), display_name);
            fflush(stdout);
            fail_count++;
            continue;
        }

        /* Run the compiled binary */
        int exit_code = run_binary(tmp_binary);

        /* Remove temp binary */
        unlink(tmp_binary);

        if (exit_code == 0) {
            printf("%s[PASS]%s %s\n",
                   color(COL_GREEN), color(COL_RESET), display_name);
            fflush(stdout);
            pass_count++;
        } else {
            printf("%s[FAIL]%s %s (exit code %d)\n",
                   color(COL_RED), color(COL_RESET), display_name, exit_code);
            fflush(stdout);
            fail_count++;
        }
    }

    /* 4. Print summary */
    int total = pass_count + fail_count;
    printf("\nResults: %d passed, %d failed, %d total\n",
           pass_count, fail_count, total);
    iron_json_report_tests(pass_count, fail_count, 0);

    strvec_free(&test_files);
    return (fail_count > 0) ? 1 : 0;
}

/* ── Test blocks: iron_test_file ─────────────────────────────────────────── */

typedef struct {
#ifdef _WIN32
    HANDLE proc;
#else
    pid_t  pid;
#endif
    bool   started;
} TestProc;

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Starts `bin <a1> <a2>` with stdout and stderr written to out_path. */
static bool start_capture(TestProc *tp, const char *bin, const char *a1,
                          const char *a2, const char *out_path) {
    tp->started = false;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE h = CreateFileA(out_path, GENERIC_WRITE, FILE_SHARE_READ, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    char cmd[8192];
    snprintf(cmd, sizeof(cmd), "\"%s\" %s %s", bin, a1, a2 ? a2 : "");
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = h;
    si.hStdError = h;
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    CloseHandle(h);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    tp->proc = pi.hProcess;
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    char *argv[] = { (char *)bin, (char *)a1, (char *)a2, NULL };
    int rc = posix_spawn(&tp->pid, bin, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return false;
#endif
    tp->started = true;
    return true;
}

/* Waits for the process; returns its exit code, minus the signal when it
 * died by one (an assertion or panic aborts), or -1000 when it could not be
 * started or waited for. */
static int finish_capture(TestProc *tp) {
    if (!tp->started) return -1000;
#ifdef _WIN32
    WaitForSingleObject(tp->proc, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(tp->proc, &code);
    CloseHandle(tp->proc);
    return (int)code;
#else
    int st = 0;
    if (waitpid(tp->pid, &st, 0) < 0) return -1000;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
#endif
}

/* Waits until the process ends or `limit` passes, by the clock of
 * now_seconds; false when it still runs. finish_capture must follow. */
static bool wait_until(TestProc *tp, double limit) {
#ifdef _WIN32
    double left = limit - now_seconds();
    return WaitForSingleObject(tp->proc, left > 0 ? (DWORD)(left * 1000) + 1 : 0) == WAIT_OBJECT_0;
#else
    struct timespec tick = { 0, 50000 };
    for (;;) {
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        /* WNOWAIT leaves the exit status for finish_capture. */
        if (waitid(P_PID, (id_t)tp->pid, &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid != 0) return true;
        if (now_seconds() >= limit) return false;
        nanosleep(&tick, NULL);
        if (tick.tv_nsec < 5000000) tick.tv_nsec += tick.tv_nsec / 2;
    }
#endif
}

static void kill_capture(TestProc *tp) {
#ifdef _WIN32
    TerminateProcess(tp->proc, 1);
#else
    kill(tp->pid, SIGKILL);
#endif
}

static char *slurp_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc(n > 0 ? (size_t)n + 1 : 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = n > 0 ? fread(buf, 1, (size_t)n, f) : 0;
    buf[got] = '\0';
    fclose(f);
    return buf;
}

static int cpu_count(void) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    return (int)n;
}

/* ── Cases: one run of one test ──────────────────────────────────────────
 *
 * A test that draws from a Gen (import testing) is run many times, each
 * time on another case, in a process of its own like every test. What a
 * case is, and how the process is told, is in src/stdlib/iron_testing.h. */

/* Seeds 0 to this less one are run every time. */
#define DEFAULT_SEEDS 16
/* With --fuzz and while a case is made smaller, a run longer than this
 * fails: a generated input that hangs must not stop the search. */
#define CASE_SECONDS 60.0
/* What making one case smaller may cost. IRON_TEST_SHRINK_SECONDS replaces
 * the time: the tests of the runner compare what is left at the end, which
 * must not depend on how busy the machine is. */
#define SHRINK_RUNS 2000
#define SHRINK_SECONDS 30.0
/* A longer token does not fit every command line. */
#define TOKEN_TAPE_MAX 2000
#define NOTE_LINES 40

/* The choices of a case; the choices after the last one are 0. */
typedef struct {
    uint64_t *v;
    size_t    n;
} Tape;

static void tape_trim(Tape *t) {
    while (t->n > 0 && t->v[t->n - 1] == 0) t->n--;
}

static bool tape_copy(Tape *to, const uint64_t *v, size_t n) {
    to->n = 0;
    to->v = (uint64_t *)malloc((n ? n : 1) * sizeof(*v));
    if (!to->v) return false;
    if (n) memcpy(to->v, v, n * sizeof(*v));
    to->n = n;
    return true;
}

static bool tape_equal(const Tape *a, const Tape *b) {
    return a->n == b->n && (a->n == 0 || memcmp(a->v, b->v, a->n * sizeof(*a->v)) == 0);
}

/* The order of "simpler", for trimmed tapes: fewer choices, then lower. */
static bool tape_less(const Tape *a, const Tape *b) {
    if (a->n != b->n) return a->n < b->n;
    for (size_t i = 0; i < a->n; i++)
        if (a->v[i] != b->v[i]) return a->v[i] < b->v[i];
    return false;
}

static bool tape_read(Tape *t, const char *path) {
    memset(t, 0, sizeof(*t));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t cap = 0;
    unsigned char b[8];
    while (fread(b, 1, 8, f) == 8) {
        if (t->n == cap) {
            uint64_t *bigger = (uint64_t *)realloc(t->v, (cap = cap ? cap * 2 : 64) * sizeof(*t->v));
            if (!bigger) break;
            t->v = bigger;
        }
        uint64_t v = 0;
        for (int i = 7; i >= 0; i--) v = v << 8 | b[i];
        t->v[t->n++] = v;
    }
    fclose(f);
    tape_trim(t);
    return true;
}

static bool tape_write(const Tape *t, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = true;
    for (size_t i = 0; i < t->n && ok; i++) {
        unsigned char b[8];
        for (int k = 0; k < 8; k++) b[k] = (unsigned char)(t->v[i] >> (8 * k));
        ok = fwrite(b, 1, 8, f) == 8;
    }
    return fclose(f) == 0 && ok;
}

/* ── Tokens ──────────────────────────────────────────────────────────────
 *
 *   iron1.<test>.<k>.s.<seed>.<check>
 *   iron1.<test>.<k>.t.<choices>.<check>
 *
 * <test> is a hash of the test's name and <k> its place among the tests of
 * that name; the choices are LEB128 numbers in base64url; <check> is a hash
 * of what comes before it, so that a token cut short is not another case. */

typedef struct {
    uint32_t test;
    int      nth;
    bool     is_seed;
    uint64_t seed;
    Tape     tape;
} Token;

static uint32_t hash_text(const char *s, size_t n) {
    uint64_t h = UINT64_C(0xCBF29CE484222325);
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * UINT64_C(0x100000001B3);
    return (uint32_t)(h ^ (h >> 32));
}

static const char k_base64url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/* The choices as text, or NULL when they are too many for a token. */
static char *encode_choices(const Tape *t) {
    if (t->n > TOKEN_TAPE_MAX) return NULL;
    unsigned char *raw = (unsigned char *)malloc(t->n * 10 + 1);
    char *out = (char *)malloc(t->n * 14 + 8);
    if (!raw || !out) { free(raw); free(out); return NULL; }
    size_t n = 0, o = 0;
    for (size_t i = 0; i < t->n; i++) {
        uint64_t v = t->v[i];
        do {
            raw[n++] = (unsigned char)((v & 0x7F) | (v > 0x7F ? 0x80 : 0));
            v >>= 7;
        } while (v);
    }
    for (size_t i = 0; i < n; i += 3) {
        uint32_t w = (uint32_t)raw[i] << 16 | (i + 1 < n ? (uint32_t)raw[i + 1] << 8 : 0) |
                     (i + 2 < n ? raw[i + 2] : 0);
        out[o++] = k_base64url[w >> 18];
        out[o++] = k_base64url[w >> 12 & 63];
        if (i + 1 < n) out[o++] = k_base64url[w >> 6 & 63];
        if (i + 2 < n) out[o++] = k_base64url[w & 63];
    }
    if (o == 0) out[o++] = 'A';   /* no choices: 6 bits, less than a byte, are none */
    out[o] = '\0';
    free(raw);
    if (o > TOKEN_TAPE_MAX) { free(out); return NULL; }
    return out;
}

static bool decode_choices(const char *s, size_t len, Tape *t) {
    memset(t, 0, sizeof(*t));
    t->v = (uint64_t *)malloc((len + 1) * sizeof(*t->v));   /* a choice is at least one byte */
    if (!t->v) return false;
    uint32_t bits = 0;
    int have = 0, shift = 0;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        const char *at = strchr(k_base64url, s[i]);
        if (!at || !s[i]) return false;
        bits = bits << 6 | (uint32_t)(at - k_base64url);
        have += 6;
        if (have < 8) continue;
        have -= 8;
        uint32_t byte = bits >> have & 0xFF;
        if (shift > 63) return false;
        v |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
        if (byte & 0x80) continue;
        t->v[t->n++] = v;
        v = 0;
        shift = 0;
    }
    return shift == 0;
}

/* A token as text (malloc). A tape too long for one gives NULL. */
static char *token_text(const Token *tk) {
    char seed[24];
    char *choices = NULL;
    if (tk->is_seed) snprintf(seed, sizeof(seed), "%llx", (unsigned long long)tk->seed);
    else if (!(choices = encode_choices(&tk->tape))) return NULL;
    const char *payload = tk->is_seed ? seed : choices;
    size_t cap = strlen(payload) + 64;
    char *out = (char *)malloc(cap);
    if (out) {
        int n = snprintf(out, cap, "iron1.%08x.%d.%c.%s", (unsigned)tk->test, tk->nth,
                         tk->is_seed ? 's' : 't', payload);
        snprintf(out + n, cap - (size_t)n, ".%08x", (unsigned)hash_text(out, (size_t)n));
    }
    free(choices);
    return out;
}

static bool token_parse(const char *text, Token *tk) {
    memset(tk, 0, sizeof(*tk));
    const char *check = strrchr(text, '.');
    if (strncmp(text, "iron1.", 6) != 0 || !check || strlen(check) != 9) return false;
    char want[16];
    snprintf(want, sizeof(want), ".%08x", (unsigned)hash_text(text, (size_t)(check - text)));
    if (strcmp(want, check) != 0) return false;
    char *end;
    tk->test = (uint32_t)strtoul(text + 6, &end, 16);
    if (*end != '.') return false;
    tk->nth = (int)strtol(end + 1, &end, 10);
    if (end[0] != '.' || (end[1] != 's' && end[1] != 't') || end[2] != '.') return false;
    const char *payload = end + 3;
    if (payload > check) return false;
    if (end[1] == 's') {
        tk->is_seed = true;
        tk->seed = strtoull(payload, &end, 16);
        return end == check;
    }
    return decode_choices(payload, (size_t)(check - payload), &tk->tape);
}

/* ── Running cases ───────────────────────────────────────────────────── */

typedef struct {
    const char *bin;
    char        base[900];   /* the start of every temporary file's name */
} CaseRunner;

/* A run under way or finished, in the files of its slot. */
typedef struct {
    int      slot;
    TestProc proc;
    double   limit;       /* the time it must end by, 0: none */
    int      code;
    bool     timed_out;
} CaseRun;

static void slot_path(const CaseRunner *r, int slot, const char *kind, char out[1024]) {
    snprintf(out, 1024, "%s_%d.%s", r->base, slot, kind);
}

static void slot_clean(const CaseRunner *r, int slot) {
    static const char *const kinds[] = { "out", "rec", "in", "notes" };
    char path[1024];
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        slot_path(r, slot, kinds[i], path);
        unlink(path);
    }
}

/* NULL removes the variable. */
static void put_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

/* Starts test `test` on the case of `tape`, or of `seed` when it is NULL. */
static void case_start(const CaseRunner *r, CaseRun *c, int slot, int test, const Tape *tape,
                       uint64_t seed, double seconds, bool notes, bool shrinking) {
    char idx[32], input[1100], path[1024], out[1024];
    memset(c, 0, sizeof(*c));
    c->slot = slot;
    slot_clean(r, slot);
    snprintf(idx, sizeof(idx), "%d", test);
    bool ready = true;
    if (tape) {
        slot_path(r, slot, "in", path);
        ready = tape_write(tape, path);
        snprintf(input, sizeof(input), "tape:%s", path);
    } else {
        snprintf(input, sizeof(input), "seed:%llx", (unsigned long long)seed);
    }
    put_env("IRON_TEST_INPUT", input);
    slot_path(r, slot, "rec", path);
    put_env("IRON_TEST_RECORD", path);
    slot_path(r, slot, "notes", path);
    put_env("IRON_TEST_NOTES", notes ? path : NULL);
    put_env("IRON_TEST_NO_DUMP", shrinking ? "1" : NULL);
    slot_path(r, slot, "out", out);
    if (ready) start_capture(&c->proc, r->bin, "--iron-test", idx, out);
    else c->proc.started = false;
    c->limit = seconds > 0 ? now_seconds() + seconds : 0;
}

static void case_finish(CaseRun *c) {
    if (c->proc.started && c->limit > 0 && !wait_until(&c->proc, c->limit)) {
        c->timed_out = true;
        kill_capture(&c->proc);
    }
    c->code = finish_capture(&c->proc);
    if (c->timed_out) c->code = -1;
}

/* Where a failed run failed, to tell its failure from another: how it
 * ended, and the first `file.iron:line` of its output, or, when there is
 * none, the first line of a panic or an assertion without its numbers. */
static void failure_place(const CaseRunner *r, const CaseRun *c, char place[256]) {
    char path[1024];
    slot_path(r, c->slot, "out", path);
    char *out = slurp_file(path);
    int n = snprintf(place, 256, "%d ", c->code);
    const char *at = out ? strstr(out, ".iron:") : NULL;
    while (at && !(at[6] >= '0' && at[6] <= '9')) at = strstr(at + 6, ".iron:");
    if (at) {
        const char *from = at, *to = at + 6;
        while (from > out && (unsigned char)from[-1] > ' ') from--;
        while (*to >= '0' && *to <= '9') to++;
        snprintf(place + n, 256 - (size_t)n, "%.*s", (int)(to - from), from);
    } else if (out && ((at = strstr(out, "iron: ")) != NULL ||
                       (at = strstr(out, "assertion failed: ")) != NULL)) {
        for (; *at && *at != '\n' && n < 255; at++)
            if (!(*at >= '0' && *at <= '9')) place[n++] = *at;
        place[n] = '\0';
    }
    free(out);
}

/* Ctrl-C ends a --fuzz run with its report; it also ends the cases that
 * are running, whose results do not count. */
static volatile sig_atomic_t s_interrupted;

static void on_interrupt(int sig) {
    (void)sig;
    s_interrupted = 1;
}

/* ── Making a failing case smaller ───────────────────────────────────── */

typedef struct {
    const CaseRunner *r;
    int     test;
    int     slot;
    char    place[256];
    Tape    best;
    int     runs;
    double  deadline;
} Shrink;

static bool shrink_over(const Shrink *s) {
    return s_interrupted || s->runs >= SHRINK_RUNS || now_seconds() >= s->deadline;
}

/* Runs the test on v[0..n]; keeps the choices it made, and says true, when
 * it fails in the same place and they are simpler than the best so far. */
static bool shrink_try(Shrink *s, const uint64_t *v, size_t n) {
    Tape cand = { (uint64_t *)v, n };
    tape_trim(&cand);
    if (!tape_less(&cand, &s->best) || shrink_over(s)) return false;
    double left = s->deadline - now_seconds();
    CaseRun c;
    case_start(s->r, &c, s->slot, s->test, &cand, 0, left < CASE_SECONDS ? left : CASE_SECONDS,
               false, true);
    case_finish(&c);
    s->runs++;
    if (!c.proc.started || c.timed_out || c.code == 0) return false;
    char place[256], path[1024];
    failure_place(s->r, &c, place);
    if (strcmp(place, s->place) != 0) return false;
    Tape made;
    slot_path(s->r, s->slot, "rec", path);
    if (!tape_read(&made, path)) return false;
    if (!tape_less(&made, &s->best)) { free(made.v); return false; }
    free(s->best.v);
    s->best = made;
    return true;
}

/* The best tape without `count` choices at `at`; with `lower`, the choice
 * before them one less (a length written before its items). */
static bool shrink_remove(Shrink *s, size_t at, size_t count, bool lower) {
    Tape t;
    if (!tape_copy(&t, s->best.v, s->best.n)) return false;
    memmove(t.v + at, t.v + at + count, (t.n - at - count) * sizeof(*t.v));
    if (lower) t.v[at - 1]--;
    bool ok = shrink_try(s, t.v, t.n - count);
    free(t.v);
    return ok;
}

static bool shrink_set(Shrink *s, size_t at, size_t count, uint64_t value) {
    Tape t;
    if (!tape_copy(&t, s->best.v, s->best.n)) return false;
    for (size_t i = 0; i < count; i++) t.v[at + i] = value;
    bool ok = shrink_try(s, t.v, t.n);
    free(t.v);
    return ok;
}

static bool shrink_round(Shrink *s) {
    bool any = false;
    /* Remove runs of choices, the long ones first, from the end. */
    for (size_t size = s->best.n; size > 0 && !shrink_over(s);
         size = size > 8 ? size / 2 : size - 1) {
        size_t step = size > 1 && (size > 8 || s->best.n > 200) ? size / 2 : 1;
        for (size_t at = s->best.n; at-- > 0 && !shrink_over(s);) {
            if (at + size > s->best.n) {
                if (size > s->best.n) break;
                at = s->best.n - size;
            }
            if (shrink_remove(s, at, size, false)) any = true;
            else if (step > 1) at = at >= step ? at - step + 1 : 0;
        }
    }
    /* Set runs of choices to 0. */
    for (size_t size = s->best.n / 2; size > 1 && !shrink_over(s); size /= 2)
        for (size_t at = 0; at + size <= s->best.n && !shrink_over(s); at += size)
            if (shrink_set(s, at, size, 0)) any = true;
    /* Lower each choice: 0, then halving the distance. */
    for (size_t i = 0; i < s->best.n && !shrink_over(s); i++) {
        if (s->best.v[i] == 0) continue;
        if (shrink_set(s, i, 1, 0)) { any = true; continue; }
        uint64_t low = 0;   /* does not fail, as far as known */
        while (i < s->best.n && s->best.v[i] - low > 1 && !shrink_over(s)) {
            uint64_t high = s->best.v[i], mid = low + (high - low) / 2;
            if (shrink_set(s, i, 1, mid) && i < s->best.n && s->best.v[i] <= mid && s->best.v[i] > low) any = true;
            else if (i < s->best.n && s->best.v[i] <= low) break;
            else low = mid;
        }
    }
    /* Lower a choice by one and remove some after it. */
    for (size_t i = 0; s->best.n <= 64 && i < s->best.n && !shrink_over(s); i++)
        for (size_t k = 1; k <= 4 && i + 1 + k <= s->best.n && s->best.v[i] > 0; k++)
            if (shrink_remove(s, i + 1, k, true)) { any = true; k = 0; }
    return any;
}

/* ── Reports ─────────────────────────────────────────────────────────── */

static void print_indented(char *text, const char *indent, int max_lines) {
    int n = 0;
    for (char *line = text; *line; n++) {
        if (max_lines > 0 && n == max_lines) {
            printf("%s...\n", indent);
            return;
        }
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        /* A program on Windows ends its lines with CR LF, and printf adds a
         * CR of its own there. */
        size_t len = strlen(line);
        if (nl && len > 0 && line[len - 1] == '\r') line[len - 1] = '\0';
        printf("%s%s\n", indent, line);
        if (!nl) break;
        line = nl + 1;
    }
}

typedef struct {
    CaseRunner r;
    StrVec     names;
    const char *replay_command;
    int        audited;   /* failures the borrow audit reported */
} TestRun;

static void print_verdict(const TestRun *t, int test, bool ok) {
    printf("test %s ... %s%s%s", t->names.items[test], color(ok ? COL_GREEN : COL_RED),
           ok ? "ok" : "FAILED", color(COL_RESET));
}

/* The output of a run, indented, as every failed test shows it. */
static void print_output(TestRun *t, int slot) {
    char path[1024];
    slot_path(&t->r, slot, "out", path);
    char *out = slurp_file(path);
    if (out && strstr(out, "borrow audit:")) t->audited++;
    if (out && *out) print_indented(out, "    ", 0);
    free(out);
}

static void print_input(const TestRun *t, int slot, const char *from) {
    char path[1024];
    slot_path(&t->r, slot, "notes", path);
    char *notes = slurp_file(path);
    printf("    input (%s)%s\n", from, notes && *notes ? ":" : ": no value was drawn");
    if (notes && *notes) print_indented(notes, "      ", NOTE_LINES);
    free(notes);
}

/* Which test of its name `test` is, counted from 0. */
static int name_place(const TestRun *t, int test) {
    int nth = 0;
    for (int i = 0; i < test; i++)
        if (strcmp(t->names.items[i], t->names.items[test]) == 0) nth++;
    return nth;
}

/* Reports the failed run `c` of `test` on `seed`: makes the case smaller,
 * runs what is left once more for its values and output, and prints the
 * token of exactly that run. `slot` is a free one, for these runs. */
static void report_failed_case(TestRun *t, int test, const CaseRun *c, uint64_t seed, int slot) {
    char path[1024], from[160];
    const char *name = t->names.items[test];
    Token tk;
    memset(&tk, 0, sizeof(tk));
    tk.test = hash_text(name, strlen(name));
    tk.nth = name_place(t, test);
    tk.is_seed = true;
    tk.seed = seed;
    char *token = NULL;
    snprintf(from, sizeof(from), "seed %llx", (unsigned long long)seed);

    if (!c->timed_out && c->proc.started) {
        Shrink s;
        memset(&s, 0, sizeof(s));
        s.r = &t->r;
        s.test = test;
        s.slot = slot;
        const char *budget = getenv("IRON_TEST_SHRINK_SECONDS");
        s.deadline = now_seconds() + (budget && *budget ? strtod(budget, NULL) : SHRINK_SECONDS);
        failure_place(&t->r, c, s.place);
        slot_path(&t->r, c->slot, "rec", path);
        if (tape_read(&s.best, path)) {
            Tape first;
            bool have_first = tape_copy(&first, s.best.v, s.best.n);
            while (!shrink_over(&s) && shrink_round(&s)) { }
            Token shorter = tk;
            shorter.is_seed = false;
            shorter.tape = s.best;
            token = token_text(&shorter);
            if (token) {
                tk = shorter;
                if (have_first && !tape_equal(&first, &s.best))
                    snprintf(from, sizeof(from), "seed %llx, made smaller in %d runs",
                             (unsigned long long)seed, s.runs);
            } else {
                free(s.best.v);
            }
            if (have_first) free(first.v);
        }
    }
    if (!token) token = token_text(&tk);

    CaseRun last;
    case_start(&t->r, &last, slot, test, tk.is_seed ? NULL : &tk.tape, seed,
               c->limit > 0 ? CASE_SECONDS : 0, true, false);
    case_finish(&last);
    print_verdict(t, test, false);
    printf("\n");
    print_input(t, slot, from);
    if (last.code == 0) {
        printf("    the case failed, and passed when it was run again: the test depends on\n"
               "    something besides its generated input. The output of the run that failed:\n");
        print_output(t, c->slot);
    } else {
        print_output(t, slot);
    }
    if (!c->proc.started) printf("    the test program could not be started\n");
    if (c->timed_out) printf("    did not finish in %.0f seconds\n", CASE_SECONDS);
    if (token) printf("    replay: %s --replay %s\n", t->replay_command, token);
    fflush(stdout);
    free(token);
    if (!tk.is_seed) free(tk.tape.v);
    slot_clean(&t->r, slot);
}

/* Runs seeds first..first+count-1 of `test`, `width` at a time. The first
 * failure is reported (the lowest seed, so that every run reports the
 * same) and ends the search. */
static bool run_seeds(TestRun *t, int test, uint64_t first, int count, int width, int slot0) {
    CaseRun runs[16];
    for (int base = 0; base < count; base += width) {
        int n = count - base < width ? count - base : width;
        for (int k = 0; k < n; k++)
            case_start(&t->r, &runs[k], slot0 + k, test, NULL, first + (uint64_t)(base + k), 0, false, false);
        for (int k = 0; k < n; k++) case_finish(&runs[k]);
        int bad = -1;
        for (int k = 0; k < n && bad < 0; k++)
            if (runs[k].code != 0) bad = k;
        if (bad >= 0) report_failed_case(t, test, &runs[bad], first + (uint64_t)(base + bad), slot0 + width);
        for (int k = 0; k < n; k++) slot_clean(&t->r, slot0 + k);
        if (bad >= 0) return false;
    }
    return true;
}

/* `iron test --fuzz`: new cases for the tests of tests[0..n], one batch of
 * each test after the other, until each has had `count` or `seconds` are
 * over. Returns how many tests failed; each is reported when it fails. */
static int fuzz(TestRun *t, const int *tests, int n, uint64_t count, double seconds, int width, int slot0) {
    void (*before)(int) = signal(SIGINT, on_interrupt);
    if (count) printf("fuzzing %d test%s: %llu new cases each\n", n, n == 1 ? "" : "s", (unsigned long long)count);
    else printf("fuzzing %d test%s for %.0f s\n", n, n == 1 ? "" : "s", seconds);
    fflush(stdout);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    /* Another start each time; never near the seeds every run has. */
    uint64_t seed = ((uint64_t)ts.tv_sec * UINT64_C(1000000007) + (uint64_t)ts.tv_nsec) ^
                    (uint64_t)getpid() << 40;
    seed |= UINT64_C(1) << 62;
    uint64_t *done = (uint64_t *)calloc((size_t)n, sizeof(*done));
    bool *failed = (bool *)calloc((size_t)n, sizeof(*failed));
    int nfailed = 0, left = n;
    double end = now_seconds() + seconds;
    while (done && failed && left > 0 && !s_interrupted && (count || now_seconds() < end)) {
        for (int i = 0; i < n && !s_interrupted && (count || now_seconds() < end); i++) {
            if (failed[i] || (count && done[i] >= count)) continue;
            CaseRun runs[16];
            int m = count && count - done[i] < (uint64_t)width ? (int)(count - done[i]) : width;
            for (int k = 0; k < m; k++)
                case_start(&t->r, &runs[k], slot0 + k, tests[i], NULL, seed + (uint64_t)k, CASE_SECONDS, false, false);
            for (int k = 0; k < m; k++) case_finish(&runs[k]);
            bool cut = s_interrupted;
            for (int k = 0; k < m && !failed[i] && !cut; k++) {
                if (runs[k].code == 0) continue;
                /* The time it takes to report one is not taken from the others. */
                double from = now_seconds();
                report_failed_case(t, tests[i], &runs[k], seed + (uint64_t)k, slot0 + width);
                end += now_seconds() - from;
                failed[i] = true;
                nfailed++;
                left--;
            }
            for (int k = 0; k < m; k++) slot_clean(&t->r, slot0 + k);
            seed += (uint64_t)m;
            if (!cut) done[i] += (uint64_t)m;
            if (!failed[i] && count && done[i] >= count) left--;
        }
    }
    if (before != SIG_ERR) signal(SIGINT, before);
    if (s_interrupted) printf("interrupted\n");
    for (int i = 0; done && failed && i < n; i++) {
        if (failed[i]) continue;
        print_verdict(t, tests[i], true);
        printf(" (%llu cases)\n", (unsigned long long)done[i] + DEFAULT_SEEDS);
    }
    free(done);
    free(failed);
    return nfailed;
}

/* `iron test --replay`: the one case of the token. */
static int replay(TestRun *t, const char *text) {
    Token tk;
    if (!token_parse(text, &tk)) {
        fprintf(stderr, "error: '%s' is not a whole --replay token\n", text);
        free(tk.tape.v);
        return 1;
    }
    int test = -1;
    for (int i = 0; i < t->names.count && test < 0; i++)
        if (hash_text(t->names.items[i], strlen(t->names.items[i])) == tk.test && name_place(t, i) == tk.nth)
            test = i;
    if (test < 0) {
        fprintf(stderr, "error: no test here has the name of the one this --replay token was made for\n");
        free(tk.tape.v);
        return 1;
    }
    CaseRun c;
    case_start(&t->r, &c, 0, test, tk.is_seed ? NULL : &tk.tape, tk.seed, 0, true, false);
    case_finish(&c);
    print_verdict(t, test, c.code == 0);
    printf("\n");
    print_input(t, 0, "from the token");
    char path[1024];
    slot_path(&t->r, 0, "rec", path);
    Tape made;
    bool drew = tape_read(&made, path);
    if (!drew)
        printf("    note: the test takes no generated input; the token was made when it did\n");
    else if (!tk.is_seed && !tape_equal(&made, &tk.tape))
        printf("    note: the test does not draw its values as it did when the token was made,\n"
               "    so this is not the same case\n");
    free(made.v);
    if (c.code != 0) print_output(t, 0);
    slot_clean(&t->r, 0);
    free(tk.tape.v);
    printf("\n%d passed, %d failed", c.code == 0, c.code != 0);
    if (t->names.count > 1) printf(", %d filtered out", t->names.count - 1);
    printf("\n");
    return c.code == 0 ? 0 : 1;
}

bool iron_test_parse_fuzz(const char *text, uint64_t *count, double *seconds) {
    uint64_t n = 0;
    const char *c = text;
    for (; *c >= '0' && *c <= '9'; c++) {
        if (n > UINT64_C(100000000000)) return false;
        n = n * 10 + (uint64_t)(*c - '0');
    }
    if (c == text || n == 0) return false;
    *count = 0;
    *seconds = 0;
    if (*c == '\0') { *count = n; return true; }
    if (c[1] != '\0') return false;
    if (*c == 's') *seconds = (double)n;
    else if (*c == 'm') *seconds = (double)n * 60;
    else if (*c == 'h') *seconds = (double)n * 3600;
    else return false;
    return true;
}

/* The test names of the program, one per line of --iron-list. */
static bool list_tests(TestRun *t) {
    char path[1024];
    slot_path(&t->r, 0, "out", path);
    TestProc lp;
    char *text = NULL;
    if (start_capture(&lp, t->r.bin, "--iron-list", NULL, path) && finish_capture(&lp) == 0)
        text = slurp_file(path);
    unlink(path);
    if (!text) return false;
    for (char *line = text; *line; ) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len > 0 && line[len - 1] == '\r') len--;
        char *name = (char *)malloc(len + 1);
        if (name) { memcpy(name, line, len); name[len] = '\0'; strvec_push(&t->names, name); }
        if (!nl) break;
        line = nl + 1;
    }
    free(text);
    return true;
}

/* Runs the tests whose name contains the filter. */
static int run_tests(TestRun *t, const IronTestOpts *o, uint64_t fuzz_count, double fuzz_seconds) {
    int total = t->names.count, nsel = 0;
    int *selected = (int *)calloc(total > 0 ? (size_t)total : 1, sizeof(int));
    int *generated = (int *)calloc(total > 0 ? (size_t)total : 1, sizeof(int));
    CaseRun *runs = (CaseRun *)calloc(total > 0 ? (size_t)total : 1, sizeof(*runs));
    if (!selected || !generated || !runs) { free(selected); free(generated); free(runs); return 1; }
    for (int i = 0; i < total; i++)
        if (!o->filter || strstr(t->names.items[i], o->filter)) selected[nsel++] = i;
    int failed = 0;
    if (nsel == 0) {
        printf("%s\n", total == 0 ? "no tests found" : "no test matches the filter");
        iron_json_report_tests(0, 0, total);
        goto done;
    }

    /* Run them in batches of one per CPU, each in its own process, so an
     * assertion or panic fails only its test. A test that takes generated
     * input runs on seed 0 here. */
    int width = cpu_count();
    for (int base = 0; base < nsel; base += width) {
        int n = nsel - base < width ? nsel - base : width;
        for (int k = 0; k < n; k++)
            case_start(&t->r, &runs[base + k], base + k, selected[base + k], NULL, 0, 0, false, false);
        for (int k = 0; k < n; k++) case_finish(&runs[base + k]);
    }

    /* The slots from nsel on are free for further cases. */
    int passed = 0, ngen = 0;
    for (int s = 0; s < nsel; s++) {
        char path[1024];
        slot_path(&t->r, s, "rec", path);
        bool takes_input = access(path, F_OK) == 0;
        if (takes_input) {
            bool ok = runs[s].code == 0;
            if (!ok) {
                report_failed_case(t, selected[s], &runs[s], 0, nsel);
            } else {
                ok = run_seeds(t, selected[s], 1, DEFAULT_SEEDS - 1, width, nsel);
            }
            if (!ok) failed++;
            else if (o->fuzz) generated[ngen++] = selected[s];
            else {
                print_verdict(t, selected[s], true);
                printf(" (%d cases)\n", DEFAULT_SEEDS);
                passed++;
            }
        } else if (runs[s].code == 0) {
            print_verdict(t, selected[s], true);
            printf("\n");
            passed++;
        } else {
            print_verdict(t, selected[s], false);
            printf("\n");
            print_output(t, s);
            failed++;
        }
        slot_clean(&t->r, s);
    }
    if (ngen > 0) {
        int bad = fuzz(t, generated, ngen, fuzz_count, fuzz_seconds, width, nsel);
        failed += bad;
        passed += ngen - bad;
    } else if (o->fuzz && failed == 0) {
        printf("nothing to fuzz: none of these tests takes generated input (`import testing`)\n");
    }
    printf("\n%d passed, %d failed", passed, failed);
    if (nsel < total) printf(", %d filtered out", total - nsel);
    printf("\n");
    iron_json_report_tests(passed, failed, total - nsel);
    /* docs/dev/BORROW-CHECK.md, "Run-time checks as an oracle" */
    if (t->audited > 0)
        printf("%d of the failed tests stopped at a run-time check in code the borrow checker "
               "verified (\"borrow audit\" above): a checker bug, unless manual 6.9.12 lists "
               "the case\n", t->audited);
done:
    fflush(stdout);
    free(selected);
    free(generated);
    free(runs);
    return failed > 0 ? 1 : 0;
}

/* Prints a report a test process has written, and removes it. */
static bool print_report(const char *path) {
    char *text = slurp_file(path);
    bool any = text && *text;
    if (any) print_indented(text, "    ", 0);
    free(text);
    unlink(path);
    return any;
}

/* --allocations: `t` holds the program that counts, `timed` the ordinary
 * one. One test at a time, so that nothing else runs beside the timed one. */
static int run_allocations(TestRun *t, const IronTestOpts *o, const char *timed) {
    CaseRunner ordinary = t->r;
    ordinary.bin = timed;
    char counts[1024], times[1024];
    slot_path(&t->r, 0, "allocations", counts);
    slot_path(&t->r, 0, "times", times);
    put_env("IRON_TEST_WARMUP", o->warmup);
    int passed = 0, failed = 0, reports = 0;
    for (int i = 0; i < t->names.count; i++) {
        if (o->filter && !strstr(t->names.items[i], o->filter)) continue;
        CaseRun c;
        put_env("IRON_TEST_ALLOCATIONS", counts);
        case_start(&t->r, &c, 0, i, NULL, 0, 0, false, false);
        case_finish(&c);
        put_env("IRON_TEST_ALLOCATIONS", NULL);
        print_verdict(t, i, c.code == 0);
        printf("\n");
        if (c.code != 0) {
            print_output(t, 0);
            unlink(counts);
            failed++;
            continue;
        }
        passed++;
        if (!print_report(counts)) continue;
        reports++;
        put_env("IRON_TEST_TIMES", times);
        case_start(&ordinary, &c, 0, i, NULL, 0, 0, false, false);
        case_finish(&c);
        put_env("IRON_TEST_TIMES", NULL);
        if (!print_report(times) && c.code != 0) printf("    no times: the test fails without the counters\n");
        fflush(stdout);
    }
    slot_clean(&t->r, 0);
    if (passed + failed == 0) printf("no test matches the filter\n");
    else if (reports == 0 && failed == 0)
        printf("nothing to report: none of these tests marks a region (Region.begin of `import testing`)\n");
    printf("\n%d passed, %d failed\n", passed, failed);
    fflush(stdout);
    return failed > 0 ? 1 : 0;
}

int iron_test_file(const char *source, const IronTestOpts *o) {
    init_color();
    if (o->allocations) {
        if (o->fuzz || o->replay) {
            fprintf(stderr, "error: --allocations runs each test once: it takes no %s\n", o->fuzz ? "--fuzz" : "--replay");
            return 1;
        }
        if (o->warmup && (!*o->warmup || strlen(o->warmup) > 9 || strspn(o->warmup, "0123456789") != strlen(o->warmup))) {
            fprintf(stderr, "error: --allocations takes the number of passes to leave out, not '%s'\n", o->warmup);
            return 1;
        }
    }
    uint64_t fuzz_count = 0;
    double fuzz_seconds = 0;
    if (o->fuzz && !iron_test_parse_fuzz(o->fuzz, &fuzz_count, &fuzz_seconds)) {
        fprintf(stderr, "error: --fuzz takes a number of cases (5000) or a time (30s, 10m, 2h), not '%s'\n", o->fuzz);
        return 1;
    }
    if (o->replay && (o->fuzz || o->filter)) {
        fprintf(stderr, "error: --replay runs one case: it takes no %s\n", o->fuzz ? "--fuzz" : "filter");
        return 1;
    }
    if (o->replay) {
        /* Before the build, which can take a while. */
        Token tk;
        bool ok = token_parse(o->replay, &tk);
        free(tk.tape.v);
        if (!ok) {
            fprintf(stderr, "error: '%s' is not a whole --replay token\n", o->replay);
            return 1;
        }
    }
    const char *tmpdir = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmpdir || !*tmpdir) tmpdir = getenv("TEMP");
    if (!tmpdir || !*tmpdir) tmpdir = ".";
    const char *exe_ext = ".exe";
#else
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    const char *exe_ext = "";
#endif
    char bin[4600];
    TestRun t;
    memset(&t, 0, sizeof(t));
    snprintf(t.r.base, sizeof(t.r.base), "%s/iron_tests_%d", tmpdir, (int)getpid());
    snprintf(bin, sizeof(bin), "%s%s", t.r.base, exe_ext);
    t.r.bin = bin;
    t.replay_command = o->replay_command;

    IronBuildOpts opts;
    memset(&opts, 0, sizeof(opts));
    opts.test_mode = true;
    opts.strict_v3 = true;
    opts.quiet = true;
    opts.dev = o->dev;
    char timed[1100] = "";
    if (o->allocations) {
        snprintf(timed, sizeof(timed), "%s_timed%s", t.r.base, exe_ext);
        opts.count_allocations = true;
    }
    /* The program an unchanged package built the last time is run again;
     * the tests always run. (Not with --allocations, which has two.) */
    const char *kept = o->allocations ? NULL : iron_result_cache_test_program();
    int built = 0;
    if (kept) snprintf(bin, sizeof(bin), "%s", kept);
    else built = iron_build(source, bin, opts);
    if (built == 0 && o->allocations) {
        opts.count_allocations = false;
        built = iron_build(source, timed, opts);
        if (built != 0) unlink(bin);
    }
    if (built != 0) {
        printf("%s[FAIL]%s %s (compilation error)\n", color(COL_RED), color(COL_RESET), source);
        return 1;
    }
    if (!kept && !o->allocations) iron_result_cache_keep_test_program(bin);
    int ret = 1;
    if (!list_tests(&t)) fprintf(stderr, "iron test: could not list the tests of %s\n", source);
    else if (o->allocations) ret = run_allocations(&t, o, timed);
    else if (o->replay) ret = replay(&t, o->replay);
    else ret = run_tests(&t, o, fuzz_count, fuzz_seconds);
    strvec_free(&t.names);
    unlink(bin);
    if (*timed) unlink(timed);
    return ret;
}
