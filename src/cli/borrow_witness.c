/* borrow_witness.c — a failing run for a borrow-check rejection (#1125,
 * #1156). See borrow_witness.h. */

#include "cli/borrow_witness.h"

#include "analyzer/borrow_fix.h"
#include "analyzer/types.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#define WITNESS_EXE ".exe"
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
#define WITNESS_EXE ""
#endif
#include "util/io_record.h"   /* last: what is read here is recorded */

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* How long the build and each run may take. IRON_WITNESS_BUILD_SECONDS
 * and IRON_WITNESS_RUN_SECONDS change them (a slow machine; a test of the
 * time limit). */
#define WITNESS_BUILD_SECONDS limit("IRON_WITNESS_BUILD_SECONDS", 120)
#define WITNESS_RUN_SECONDS   limit("IRON_WITNESS_RUN_SECONDS", 20)

static int limit(const char *name, int seconds) {
    const char *v = getenv(name);
    if (!v || !*v) return seconds;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (*end || n < 0 || n > 86400) return seconds;
    return (int)n;
}

/* What run() returns for a command killed at its time limit. */
#define RUN_TIMED_OUT (-2)

/* ── Text ────────────────────────────────────────────────────────────────── */

typedef struct {
    char  *buf;
    size_t len, cap;
    bool   failed;
} Buf;

static void put(Buf *b, const char *s) {
    size_t n = strlen(s);
    if (b->failed) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n + 1) cap *= 2;
        char *grown = (char *)realloc(b->buf, cap);
        if (!grown) { b->failed = true; return; }
        b->buf = grown;
        b->cap = cap;
    }
    memcpy(b->buf + b->len, s, n + 1);
    b->len += n;
}

static void putf(Buf *b, const char *fmt, const char *a, const char *c) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), fmt, a ? a : "", c ? c : "");
    put(b, tmp);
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

/* The program's own `main` gets another name, so the harness's is the
 * entry point: `func main(` at the start of a line, after `pub `. */
static char *rename_main(const char *text) {
    Buf b = { 0 };
    const char *at = text;
    for (const char *p = text; (p = strstr(p, "func main(")) != NULL; p += 10) {
        const char *line = p;
        while (line > text && line[-1] != '\n') line--;
        const char *q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (strncmp(q, "pub ", 4) == 0) q += 4;
        if (q != p) continue;
        size_t n = (size_t)(p - at);
        char *chunk = (char *)malloc(n + 1);
        if (!chunk) { free(b.buf); return NULL; }
        memcpy(chunk, at, n);
        chunk[n] = '\0';
        put(&b, chunk);
        free(chunk);
        put(&b, "func iron_witness_own_main(");
        at = p + 10;
    }
    put(&b, at);
    if (b.failed) { free(b.buf); return NULL; }
    return b.buf;
}

char *iron_witness_program_text(const IronWitnessProgram *prog, size_t *out_len) {
    char *plain = without_hints(prog->text, prog->len);
    if (!plain || !prog->harness) {
        if (plain && out_len) *out_len = strlen(plain);
        return plain;
    }
    char *renamed = rename_main(plain);
    free(plain);
    if (!renamed) return NULL;
    size_t len = strlen(renamed);
    char *out = NULL;
    if (prog->packed && prog->harness_file) {
        size_t start, count;
        if (iron_packed_file_range(renamed, len, prog->harness_file, &start, &count)) {
            Buf part = { 0 };
            char *mine = (char *)malloc(count + 1);
            if (mine) {
                memcpy(mine, renamed + start, count);
                mine[count] = '\0';
                put(&part, mine);
                free(mine);
                if (part.len && part.buf[part.len - 1] != '\n') put(&part, "\n");
                put(&part, prog->harness);
                if (!part.failed)
                    out = iron_packed_replace_file(renamed, len, prog->harness_file, part.buf,
                                                   part.len, &len);
            }
            free(part.buf);
        }
    } else {
        Buf b = { 0 };
        put(&b, renamed);
        if (b.len && b.buf[b.len - 1] != '\n') put(&b, "\n");
        put(&b, prog->harness);
        if (!b.failed) out = b.buf;
        else free(b.buf);
        len = out ? strlen(out) : 0;
    }
    free(renamed);
    if (out && out_len) *out_len = len;
    return out;
}

/* ── A harness for a function `main` does not reach ──────────────────────── */

typedef struct {
    const Iron_Program *program;
    Buf                *pre;     /* the locals the call needs, one per line */
    int                 next;    /* the next local's number */
    char               *why;
    size_t              why_size;
} Harness;

static bool value_of(Harness *h, const Iron_Type *t, int depth, Buf *out);

static const Iron_MethodDecl *init_of(const Harness *h, const char *type) {
    int total = h->program->decl_count + h->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = h->program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
        if (m->is_init && !m->init_name && m->type_name && strcmp(m->type_name, type) == 0)
            return m;
    }
    return NULL;
}

static bool fail(Harness *h, const char *what, const Iron_Type *t) {
    if (h->why[0]) return false;
    Iron_Arena a = iron_arena_create(1024);
    const char *name = t ? iron_type_to_string(t, &a) : "?";
    snprintf(h->why, h->why_size, "%s `%s`", what, name ? name : "?");
    iron_arena_free(&a);
    return false;
}

/* `T(...)` for an object declared in the program: its `init`'s parameters,
 * or its fields when it has no `init`. */
static bool object_value(Harness *h, const Iron_ObjectDecl *od, const Iron_Type *t, int depth,
                         Buf *out) {
    if (!od || !od->name || od->generic_param_count > 0 || od->is_patch)
        return fail(h, "a value of the generic or builtin type", t);
    if (depth > 3) return fail(h, "a value nested more than three objects deep, of type", t);
    put(out, od->name);
    put(out, "(");
    const Iron_MethodDecl *init = init_of(h, od->name);
    bool first = true;
    if (init) {
        for (int i = iron_method_recv_count(init); i < init->param_count; i++) {
            const Iron_Param *p = (const Iron_Param *)init->params[i];
            if (!first) put(out, ", ");
            first = false;
            if (!value_of(h, p->resolved_type, depth + 1, out)) return false;
        }
    } else {
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            if (!f || f->kind != IRON_NODE_FIELD) continue;
            if (!first) put(out, ", ");
            first = false;
            if (!value_of(h, f->resolved_type ? f->resolved_type : f->field_type_cached,
                          depth + 1, out))
                return false;
        }
    }
    put(out, ")");
    return true;
}

/* A local holding `value`, declared before the call: its name. */
static void local(Harness *h, const char *kw, const char *type, const char *value, Buf *out) {
    char name[32];
    snprintf(name, sizeof(name), "witness_%d", h->next++);
    put(h->pre, "    ");
    put(h->pre, kw);
    put(h->pre, " ");
    put(h->pre, name);
    if (type) {
        put(h->pre, ": ");
        put(h->pre, type);
    }
    put(h->pre, " = ");
    put(h->pre, value);
    put(h->pre, "\n");
    put(out, name);
}

static bool value_of(Harness *h, const Iron_Type *t, int depth, Buf *out) {
    if (!t) return fail(h, "a parameter of a type not known", NULL);
    if (iron_type_is_integer(t)) { put(out, "1"); return true; }
    if (iron_type_is_float(t)) { put(out, "1.0"); return true; }
    switch ((int)t->kind) {
    case IRON_TYPE_BOOL: put(out, "true"); return true;
    case IRON_TYPE_STRING: put(out, "\"witness\""); return true;
    case IRON_TYPE_NULLABLE: put(out, "null"); return true;
    case IRON_TYPE_OBJECT:
        if (t->object.elem || t->object.elem2) return fail(h, "a value of the container type", t);
        return object_value(h, t->object.decl, t, depth, out);
    case IRON_TYPE_PTR: {
        if (t->ptr.is_unchecked || !t->ptr.pointee) return fail(h, "an unchecked pointer", t);
        Buf v = { 0 };
        bool ok = value_of(h, t->ptr.pointee, depth + 1, &v);
        if (ok && !v.failed) local(h, "var", NULL, v.buf, out);
        free(v.buf);
        return ok;
    }
    case IRON_TYPE_ARRAY: {
        if (t->array.size >= 0) return fail(h, "a value of the fixed array type", t);
        Iron_Arena a = iron_arena_create(1024);
        const char *name = iron_type_to_string(t, &a);
        if (name) local(h, "var", name, "[]", out);
        iron_arena_free(&a);
        return name != NULL;
    }
    default:
        return fail(h, "a parameter of type", t);
    }
}

static const Iron_ObjectDecl *object_named(const Iron_Program *program, const char *name) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; name && i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_OBJECT_DECL && ((const Iron_ObjectDecl *)d)->name &&
            strcmp(((const Iron_ObjectDecl *)d)->name, name) == 0 &&
            !((const Iron_ObjectDecl *)d)->is_patch)
            return (const Iron_ObjectDecl *)d;
    }
    return NULL;
}

char *iron_witness_harness(const Iron_Program *program, const Iron_Node *decl, char *why,
                           size_t why_size) {
    why[0] = '\0';
    if (!program || !decl) {
        snprintf(why, why_size, "the function is not known");
        return NULL;
    }
    Buf pre = { 0 }, call = { 0 };
    Harness h = { program, &pre, 0, why, why_size };
    Iron_Node **params;
    int count, first = 0;
    bool ok = true;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)decl;
        if (fd->generic_param_count > 0 || fd->is_test || fd->is_extern || !fd->name) {
            snprintf(why, why_size, "a generic, extern or test function is not called directly");
            return NULL;
        }
        params = fd->params;
        count = fd->param_count;
        put(&call, fd->name);
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        if (md->generic_param_count > 0 || md->is_init || md->is_drop || md->is_copy ||
            md->is_array_extension || !md->type_name || !md->method_name) {
            snprintf(why, why_size, "an `init`, `drop`, `copy` or generic method is not called "
                                    "directly");
            return NULL;
        }
        params = md->params;
        count = md->param_count;
        if (md->is_static) {
            put(&call, md->type_name);
        } else {
            /* The receiver: built from its declared type, or the type the
             * method belongs to. */
            Buf recv = { 0 };
            first = iron_method_recv_count(md);
            if (first > 0)
                ok = value_of(&h, ((const Iron_Param *)params[0])->resolved_type, 0, &recv);
            else
                ok = object_value(&h, object_named(program, md->type_name), NULL, 0, &recv);
            if (ok && !recv.failed) local(&h, "var", NULL, recv.buf, &call);
            free(recv.buf);
        }
        put(&call, ".");
        put(&call, md->method_name);
    } else {
        snprintf(why, why_size, "not a function");
        return NULL;
    }
    put(&call, "(");
    for (int i = first; ok && i < count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (i > first) put(&call, ", ");
        if (p->is_var) {
            Buf v = { 0 };
            ok = value_of(&h, p->resolved_type, 0, &v);
            if (ok && !v.failed) local(&h, "var", NULL, v.buf, &call);
            free(v.buf);
        } else {
            ok = value_of(&h, p->resolved_type, 0, &call);
        }
    }
    put(&call, ")");
    char *out = NULL;
    if (ok && !pre.failed && !call.failed) {
        Buf b = { 0 };
        put(&b, "\n-- The harness of `iron check --emit-witness`: it calls the function once.\n");
        put(&b, "func main() {\n");
        if (pre.buf) put(&b, pre.buf);
        putf(&b, "    %s\n", call.buf, NULL);
        put(&b, "}\n");
        if (!b.failed) out = b.buf;
        else free(b.buf);
    } else if (!why[0]) {
        snprintf(why, why_size, "out of memory");
    }
    free(pre.buf);
    free(call.buf);
    return out;
}

/* ── Running it ──────────────────────────────────────────────────────────── */

static const char *base(const char *path) {
    const char *s = strrchr(path, '/');
#ifdef _WIN32
    const char *w = strrchr(path, '\\');
    if (w && (!s || w > s)) s = w;
#endif
    return s ? s + 1 : path;
}

static bool write_file(const char *path, const char *text, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, len, f) == len;
    return fclose(f) == 0 && ok;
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

static void remove_file(const char *path) {
#ifdef _WIN32
    DeleteFileA(path);
#else
    unlink(path);
#endif
}

static void make_dir(const char *path) {
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0755);
#endif
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* The directory of this executable. */
static bool self_dir(char *buf, size_t size) {
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)size);
    if (n == 0 || n >= (DWORD)size) return false;
#elif defined(__APPLE__)
    uint32_t n = (uint32_t)size;
    if (_NSGetExecutablePath(buf, &n) != 0) return false;
    char resolved[PATH_MAX];
    if (realpath(buf, resolved) && strlen(resolved) < size) strcpy(buf, resolved);
#else
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n < 0) return false;
    buf[n] = '\0';
#endif
    char *slash = (char *)base(buf);
    if (slash == buf) return false;
    slash[-1] = '\0';
    return true;
}

/* A new empty directory for the build. */
static bool temp_dir(char *dir, size_t size) {
#ifdef _WIN32
    char tmp[MAX_PATH + 1];
    DWORD n = GetTempPathA(sizeof(tmp), tmp);
    if (n == 0 || n > sizeof(tmp)) return false;
    static unsigned counter;
    for (int attempt = 0; attempt < 100; attempt++) {
        snprintf(dir, size, "%siron-witness-%lu-%u-%u", tmp, (unsigned long)GetCurrentProcessId(),
                 (unsigned)GetTickCount(), counter++);
        if (CreateDirectoryA(dir, NULL)) return true;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
#else
    const char *tmp = getenv("TMPDIR");
    snprintf(dir, size, "%s/iron-witness-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    return mkdtemp(dir) != NULL;
#endif
}

static void remove_dir(const char *dir) {
#ifdef _WIN32
    RemoveDirectoryA(dir);
#else
    rmdir(dir);
#endif
}

#ifdef _WIN32
/* One argument of a command line, quoted as the C runtime parses it. */
static void quote_arg(Buf *b, const char *a) {
    if (*a && !strpbrk(a, " \t\"")) { put(b, a); return; }
    put(b, "\"");
    for (const char *p = a;; p++) {
        int slashes = 0;
        while (*p == '\\') { slashes++; p++; }
        if (!*p) {
            for (int i = 0; i < slashes * 2; i++) put(b, "\\");
            break;
        }
        if (*p == '"') {
            for (int i = 0; i < slashes * 2 + 1; i++) put(b, "\\");
            put(b, "\"");
        } else {
            for (int i = 0; i < slashes; i++) put(b, "\\");
            char c[2] = { *p, 0 };
            put(b, c);
        }
    }
    put(b, "\"");
}
#endif

/* Run argv with stdout and stderr to `log`, stdin from the null device,
 * without IRON_PANIC_FORMAT in its environment and with `env` (NAME=value,
 * or NULL) added; kill it after `seconds`. Returns its exit code (128 plus
 * the signal for one a signal ended), -1 when it could not run, or
 * RUN_TIMED_OUT when it was killed at the time limit. */
static int run(char *const argv[], const char *log, const char *env, int seconds) {
#ifdef _WIN32
    Buf cmd = { 0 };
    for (int i = 0; argv[i]; i++) {
        if (i) put(&cmd, " ");
        quote_arg(&cmd, argv[i]);
    }
    /* The environment block: NAME=value\0 ... \0. */
    Buf envb = { 0 };
    size_t envlen = 0;
    char *block = GetEnvironmentStringsA();
    for (char *e = block; e && *e; e += strlen(e) + 1) {
        if (_strnicmp(e, "IRON_PANIC_FORMAT=", 18) == 0) continue;
        put(&envb, e);
        put(&envb, "\x01");
    }
    if (block) FreeEnvironmentStringsA(block);
    if (env) { put(&envb, env); put(&envb, "\x01"); }
    put(&envb, "\x01");
    if (cmd.failed || envb.failed) { free(cmd.buf); free(envb.buf); return -1; }
    envlen = envb.len;
    for (size_t i = 0; i < envlen; i++) if (envb.buf[i] == '\x01') envb.buf[i] = '\0';
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE out = CreateFileA(log, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE || in == INVALID_HANDLE_VALUE) {
        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
        free(cmd.buf);
        free(envb.buf);
        return -1;
    }
    STARTUPINFOA si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    /* A crash shows no dialog: the run reports it as an exit code. */
    UINT mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    BOOL started = CreateProcessA(argv[0], cmd.buf, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                                  envb.buf, NULL, &si, &pi);
    SetErrorMode(mode);
    CloseHandle(out);
    CloseHandle(in);
    free(cmd.buf);
    free(envb.buf);
    if (!started) {
        unsigned long err = (unsigned long)GetLastError();
        FILE *f = fopen(log, "wb");
        if (f) {
            fprintf(f, "%s could not start (error %lu)\n", argv[0], err);
            fclose(f);
        }
        return -1;
    }
    int code = -1;
    if (WaitForSingleObject(pi.hProcess, (DWORD)seconds * 1000u) == WAIT_OBJECT_0) {
        DWORD ec = 0;
        if (GetExitCodeProcess(pi.hProcess, &ec)) code = (int)(ec & 0x7fffffff);
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        code = RUN_TIMED_OUT;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    size_t n = 0;
    while (environ[n]) n++;
    char **envp = (char **)calloc(n + 2, sizeof(char *));
    if (!envp) { posix_spawn_file_actions_destroy(&fa); return -1; }
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (strncmp(environ[i], "IRON_PANIC_FORMAT=", 18) != 0) envp[k++] = environ[i];
    if (env) envp[k++] = (char *)env;
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    free(envp);
    if (rc != 0) {
        FILE *f = fopen(log, "wb");
        if (f) {
            fprintf(f, "%s could not start: %s\n", argv[0], strerror(rc));
            fclose(f);
        }
        return -1;
    }
    struct timespec tick = { 0, 20 * 1000 * 1000 };
    for (long waited = 0; waited < (long)seconds * 50; waited++) {
        int status;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
            return -1;
        }
        if (r < 0 && errno != EINTR) return -1;
        nanosleep(&tick, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return RUN_TIMED_OUT;
#endif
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

/* The index `--iron-list` gives the test named `name`, or -1. */
static int test_index(const char *bin, const char *log, const char *name) {
    char *argv[] = { (char *)bin, "--iron-list", NULL };
    int st = run(argv, log, NULL, WITNESS_RUN_SECONDS);
    if (st == RUN_TIMED_OUT) return RUN_TIMED_OUT;
    if (st != 0) return -1;
    char *list = slurp(log);
    int found = -1, i = 0;
    for (char *line = list; line && *line && found < 0; i++) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len && line[len - 1] == '\r') len--;
        if (len == strlen(name) && strncmp(line, name, len) == 0) found = i;
        if (!nl) break;
        line = nl + 1;
    }
    free(list);
    return found;
}

void iron_witness_run(const IronWitnessProgram *prog, IronWitnessRun *out) {
    memset(out, 0, sizeof(*out));
    char dir[PATH_MAX], ironc[PATH_MAX];
    if (!self_dir(ironc, sizeof(ironc) - 16)) {
        snprintf(out->why_not, sizeof(out->why_not), "the compiler's own path is not known");
        return;
    }
#ifdef _WIN32
    strcat(ironc, "\\ironc.exe");
#else
    strcat(ironc, "/ironc");
#endif
    if (!temp_dir(dir, sizeof(dir))) {
        snprintf(out->why_not, sizeof(out->why_not), "no temporary directory");
        return;
    }
    char src[PATH_MAX + 64], bin[PATH_MAX + 64], log[PATH_MAX + 64];
    /* The same file name: the checks and the audit name it. */
    snprintf(src, sizeof(src), "%s/%s", dir, base(prog->path));
    snprintf(bin, sizeof(bin), "%s/witness%s", dir, WITNESS_EXE);
    snprintf(log, sizeof(log), "%s/log.txt", dir);
    size_t len = 0;
    char *text = iron_witness_program_text(prog, &len);
    if (!text || !write_file(src, text, len)) {
        free(text);
        snprintf(out->why_not, sizeof(out->why_not), "the program could not be written");
        goto done;
    }
    free(text);
    {
        char *build[12];
        int n = 0;
        build[n++] = ironc;
        build[n++] = "build";
        build[n++] = "--borrow-audit";
        build[n++] = "--no-borrow-check";
        if (prog->packed) build[n++] = "--packed-source";
        if (prog->test) build[n++] = "--test";
        build[n++] = src;
        build[n++] = "-o";
        build[n++] = bin;
        build[n] = NULL;
        int st = run(build, log, NULL, WITNESS_BUILD_SECONDS);
        if (st == RUN_TIMED_OUT) {
            out->timed_out = true;
            snprintf(out->why_not, sizeof(out->why_not),
                     "the build was killed at its time limit (%d s)", WITNESS_BUILD_SECONDS);
            goto done;
        }
        if (st != 0) {
            snprintf(out->why_not, sizeof(out->why_not), "%s",
                     prog->harness ? "the harness that calls the function does not build"
                     : prog->test  ? "the test build does not build"
                                   : "the program does not build without the checker");
            goto done;
        }
    }
    {
        char idx[32];
        char *runv[4] = { bin, NULL, NULL, NULL };
        if (prog->test) {
            int i = test_index(bin, log, prog->test);
            if (i == RUN_TIMED_OUT) {
                out->timed_out = true;
                snprintf(out->why_not, sizeof(out->why_not),
                         "listing the tests was killed at its time limit (%d s)",
                         WITNESS_RUN_SECONDS);
                goto done;
            }
            if (i < 0) {
                snprintf(out->why_not, sizeof(out->why_not), "the test is not in the test build");
                goto done;
            }
            snprintf(idx, sizeof(idx), "%d", i);
            runv[1] = "--iron-test";
            runv[2] = idx;
        }
        out->attempted = true;
        /* Once in JSON, for the audit's function and rule ... */
        int st = run(runv, log, "IRON_PANIC_FORMAT=json", WITNESS_RUN_SECONDS);
        if (st == RUN_TIMED_OUT) {
            out->timed_out = true;
            st = -1;
        }
        out->exit_code = st;
        char *json = slurp(log);
        const char *audit = json ? strstr(json, "{\"borrow_audit\":") : NULL;
        if (json) {
            size_t k = 0;
            while (json[k] && json[k] != '\n' && json[k] != '\r' && k + 1 < sizeof(out->output))
                k++;
            memcpy(out->output, json, k);
            out->output[k] = '\0';
        }
        if (st > 0 && audit &&
            json_field(audit, "function", out->function, sizeof(out->function)) &&
            json_field(audit, "rule", out->rule, sizeof(out->rule))) {
            /* ... and once as text, for the message a fixture expects. */
            if (run(runv, log, NULL, WITNESS_RUN_SECONDS) == RUN_TIMED_OUT) out->timed_out = true;
            char *textlog = slurp(log);
            const char *line = textlog ? strstr(textlog, "iron: ") : NULL;
            if (line) {
                size_t k = 0;
                while (line[k] && line[k] != '\n' && line[k] != '\r' &&
                       k + 1 < sizeof(out->panic))
                    k++;
                memcpy(out->panic, line, k);
                out->panic[k] = '\0';
                out->stopped = true;
                out->output[0] = '\0';
            }
            free(textlog);
        }
        free(json);
    }
done:
    remove_file(src);
    remove_file(bin);
    remove_file(log);
#ifdef _WIN32
    {
        /* The linker's leftovers beside the program. */
        char extra[PATH_MAX + 64];
        static const char *const ext[] = { ".pdb", ".ilk", ".exp", ".lib" };
        for (int i = 0; i < 4; i++) {
            snprintf(extra, sizeof(extra), "%s/witness%s", dir, ext[i]);
            remove_file(extra);
        }
    }
#endif
    remove_dir(dir);
}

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

char *iron_witness_store(const char *dir, const char *path, const char *text, size_t len,
                         const char *expected, const char *runnable, size_t runnable_len,
                         const IronWitnessRun *wr) {
    char stem[256];
    snprintf(stem, sizeof(stem), "%s", base(path));
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';
    char p[PATH_MAX + 300], wdir[PATH_MAX + 16];
    snprintf(wdir, sizeof(wdir), "%s/witness", dir);
    make_dir(dir);
    make_dir(wdir);
    /* A trap that is already there keeps its files. */
    snprintf(p, sizeof(p), "%s/%s.expected", dir, stem);
    if (!file_exists(p)) {
        FILE *f = fopen(p, "wb");
        if (!f) return NULL;
        fprintf(f, "%s\n", expected);
        if (fclose(f) != 0) return NULL;
    }
    snprintf(p, sizeof(p), "%s/%s.iron", dir, stem);
    if (!file_exists(p) && !write_file(p, text, len)) return NULL;
    char *trap = strdup(p);
    /* The runnable sibling: the marker first, then the program without
     * the hints (and with the harness, when one confirmed it), so it
     * builds and stops at the check. */
    snprintf(p, sizeof(p), "%s/%s.iron", wdir, stem);
    FILE *f = runnable ? fopen(p, "wb") : NULL;
    if (f) {
        fprintf(f, "-- @expect-panic: %s\n", wr->panic);
        fprintf(f, "-- The run that confirms %s.iron: `iron check --emit-witness` stored it.\n",
                stem);
        fwrite(runnable, 1, runnable_len, f);
        fclose(f);
    }
    return trap;
}
