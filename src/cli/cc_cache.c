/* cc_cache.c: the C object cache of native builds (see cc_cache.h).
 *
 * Layout under the cache root (~/.iron/cache/c or $IRON_CACHE_DIR/c):
 *
 *   <flags>/                one directory per compiler + flags + environment
 *     lock                  held while runtime objects are compiled
 *     <unit>.m              manifest: the files the last compilation read
 *     <unit>-<deps>.o       the object compiled from those file contents
 *     <unit>-<deps>.e       its compiler messages, when there were any
 *   .last-prune             when entries were last expired
 *
 * <flags> hashes the compiler identity, the flags and the environment;
 * <unit> adds the source (its path, or for the generated program its
 * content); <deps> hashes the path and content of every file clang read,
 * from its -MD output. A lookup reads the manifest, hashes the files it
 * lists as they are now and takes the object of that digest if there is
 * one, so a changed header or source is a miss even when the manifest
 * still names the old object. Every file is written under a temporary name
 * and renamed into place. */
#include "cli/cc_cache.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool s_disabled = false;

void iron_cc_cache_disable(void) { s_disabled = true; }

bool iron_cc_cache_enabled(void) {
#ifdef _WIN32
    (void)s_disabled;  /* the cache is not used on Windows */
    return false;
#else
    if (s_disabled) return false;
    const char *all = getenv("IRON_NO_CACHE");
    if (all && *all && strcmp(all, "0") != 0) return false;
    const char *e = getenv("IRON_NO_C_CACHE");
    return !(e && *e && strcmp(e, "0") != 0);
#endif
}

#ifdef _WIN32

int iron_cc_cache_objects(const char *clang, const char *const *flags, int nflags,
                          IronCcUnit *units, int n, bool verbose) {
    (void)clang; (void)flags; (void)nflags; (void)units; (void)n; (void)verbose;
    return -1;
}

void iron_cc_cache_done(IronCcUnit *units, int n) { (void)units; (void)n; }

bool iron_cc_cache_inputs(const IronCcUnit *units, int n, void (*each)(const char *path)) {
    (void)units; (void)n; (void)each;
    return false;
}
long long iron_cc_now_ns(void) { return 0; }
bool iron_cc_unchanged_since(const char *path, long long since) {
    (void)path; (void)since;
    return false;
}

bool iron_cc_build_key_known(const char *key_dir, const char *clang, const char *const *argv,
                             int argc, const char *output, const IronCcUnit *units, int n,
                             char key[33]) {
    (void)key_dir; (void)clang; (void)argv; (void)argc; (void)output; (void)units; (void)n;
    (void)key;
    return false;
}

bool iron_cc_build_key_record(const char *key_dir, const char *clang, const char *const *argv,
                              int argc, const char *output, const IronCcUnit *units, int n,
                              char key[33]) {
    (void)key_dir; (void)clang; (void)argv; (void)argc; (void)output; (void)units; (void)n;
    (void)key;
    return false;
}

bool iron_cc_build_key_passed(const char *key_dir, const char *key) {
    (void)key_dir; (void)key;
    return false;
}

#else

#include "cli/toolchain.h"
#include "cli/version.h"
#include "lsp/store/sha256.h"
#include "vendor/stb_ds.h"

#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#ifdef __APPLE__
#define CC_MTIME_NS(st) ((long long)(st).st_mtimespec.tv_nsec)
#define CC_CTIME_NS(st) ((long long)(st).st_ctimespec.tv_nsec)
#else
#define CC_MTIME_NS(st) ((long long)(st).st_mtim.tv_nsec)
#define CC_CTIME_NS(st) ((long long)(st).st_ctim.tv_nsec)
#endif

long long iron_cc_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* The change time is the one a program cannot set. The kernel stamps it
 * with a clock that is behind by up to a tick, 10 ms at most, and a file
 * system without nanoseconds rounds it down to the second. */
bool iron_cc_unchanged_since(const char *path, long long since) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    long long ns = CC_CTIME_NS(st);
    long long latest = (long long)st.st_ctime * 1000000000 + (ns ? ns + 20000000 : 1000000000);
    return latest < since;
}

#define CC_PATH 4400
#define CC_RETAIN_SECONDS (3 * 24 * 3600)   /* entries unused this long are removed */
#define CC_PRUNE_INTERVAL 3600              /* at most one expiry pass per hour */
#define CC_MANIFEST_MAGIC "iron-c-cache 1"

/* Environment variables clang reads that can change an object. */
static const char *const k_env[] = {
    "SDKROOT", "MACOSX_DEPLOYMENT_TARGET", "IPHONEOS_DEPLOYMENT_TARGET",
    "CPATH", "C_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "CCC_OVERRIDE_OPTIONS",
    "SOURCE_DATE_EPOCH", NULL
};

/* ── Hashing ──────────────────────────────────────────────────────────── */

typedef struct { uint8_t d[32]; bool ok; } CcDigest;
/* File digests of this build, so a header many sources include is read once. */
static struct { char *key; CcDigest value; } *s_memo = NULL;
/* Set while a build that wants its key runs (iron_cc_build_key_known to
 * iron_cc_build_key_record): the three steps read the same files, once. */
static bool s_memo_shared = false;

static void h_str(IlspSha256Ctx *c, const char *s) {
    if (!s) s = "\x01(unset)";
    ilsp_sha256_update(c, s, strlen(s) + 1);
}

static void h_i64(IlspSha256Ctx *c, long long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    h_str(c, buf);
}

static void hex32(const uint8_t d[32], char out[33]) {
    static const char lut[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = lut[d[i] >> 4];
        out[i * 2 + 1] = lut[d[i] & 15];
    }
    out[32] = '\0';
}

static bool file_digest(const char *path, uint8_t out[32]) {
    ptrdiff_t i = shgeti(s_memo, path);
    if (i < 0) {
        CcDigest dg;
        memset(&dg, 0, sizeof(dg));
        FILE *f = fopen(path, "rb");
        if (f) {
            IlspSha256Ctx c;
            ilsp_sha256_init(&c);
            static unsigned char buf[1 << 16];
            size_t got;
            while ((got = fread(buf, 1, sizeof(buf), f)) > 0) ilsp_sha256_update(&c, buf, got);
            dg.ok = !ferror(f);
            fclose(f);
            ilsp_sha256_final(&c, dg.d);
        }
        shput(s_memo, path, dg);
        i = shgeti(s_memo, path);
    }
    if (!s_memo[i].value.ok) return false;
    memcpy(out, s_memo[i].value.d, 32);
    return true;
}

/* A shared cache can see the same driver and -march=native on different
 * processors. Ask that driver for its expansion, including the individual
 * target features. -### prints the command without compiling. Fix the
 * input, output and directory flags so a different cwd still gives a hit.
 * Without a usable answer neither cache may claim a native build. */
static bool hash_native_cpu(IlspSha256Ctx *c, const char *clang, const char *flag) {
    if (strcmp(flag, "-march=native") && strcmp(flag, "-mcpu=native") &&
        strcmp(flag, "-mtune=native")) return true;
    const char *args[] = { clang, "-###", flag, "-x", "c", "-c", "/dev/null",
                           "-o", "/dev/null", "-fdebug-compilation-dir=.",
                           "-fcoverage-compilation-dir=.", NULL };
    FILE *f = tmpfile();
    if (!f) return false;
    posix_spawn_file_actions_t actions;
    pid_t pid;
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&actions, fileno(f), STDERR_FILENO);
        if (!rc) rc = posix_spawnp(&pid, clang, &actions, NULL, (char *const *)args, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    bool found = false;
    if (!rc) {
        int status;
        pid_t done;
        do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
        if (done == pid && WIFEXITED(status) && !WEXITSTATUS(status) && !fseek(f, 0, SEEK_SET)) {
            char *line = NULL;
            size_t cap = 0;
            while (getline(&line, &cap, f) > 0) {
                if (strstr(line, "\"-cc1\"") && strstr(line, "\"-target-cpu\" \"")) {
                    h_str(c, line);
                    found = true;
                }
            }
            free(line);
            if (!feof(f) || ferror(f)) found = false;
        }
    }
    fclose(f);
    return found;
}

/* The directory key: compiler, host, flags and environment. */
static bool flags_key(const char *clang, const char *const *flags, int nflags, char out[33]) {
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    h_str(&c, CC_MANIFEST_MAGIC);
    h_str(&c, IRON_VERSION_STRING);
    h_str(&c, IRON_TOOLCHAIN_VERSION);
    h_str(&c, iron_toolchain_host());
    h_str(&c, clang);
    struct stat st;
    if (stat(clang, &st) == 0) {
        h_i64(&c, (long long)st.st_size);
        h_i64(&c, (long long)st.st_mtime);
        h_i64(&c, CC_MTIME_NS(st));
        h_i64(&c, (long long)st.st_ino);
    }
    h_str(&c, "--flags--");
    for (int i = 0; i < nflags; i++) {
        h_str(&c, flags[i]);
        if (!hash_native_cpu(&c, clang, flags[i])) return false;
    }
    h_str(&c, "--env--");
    for (int i = 0; k_env[i]; i++) {
        h_str(&c, k_env[i]);
        h_str(&c, getenv(k_env[i]));
    }
    uint8_t d[32];
    ilsp_sha256_final(&c, d);
    hex32(d, out);
    return true;
}

/* The unit key inside the directory. False when the source is unreadable. */
static bool unit_key(const char *fkey, const IronCcUnit *u, char out[33]) {
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    h_str(&c, fkey);
    if (u->program) {
        uint8_t d[32];
        if (!file_digest(u->src, d)) return false;
        h_str(&c, "program");
        ilsp_sha256_update(&c, d, 32);
        h_str(&c, u->key_path ? u->src : "");
    } else {
        h_str(&c, "source");
        h_str(&c, u->src);
    }
    uint8_t d[32];
    ilsp_sha256_final(&c, d);
    hex32(d, out);
    return true;
}

/* Digest of the dependency list as the files are now; false when one of
 * them cannot be read. */
static bool deps_key(char **deps, char out[33]) {
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    for (ptrdiff_t i = 0; i < arrlen(deps); i++) {
        uint8_t d[32];
        if (!file_digest(deps[i], d)) return false;
        h_str(&c, deps[i]);
        ilsp_sha256_update(&c, d, 32);
    }
    uint8_t d[32];
    ilsp_sha256_final(&c, d);
    hex32(d, out);
    return true;
}

/* ── Files ────────────────────────────────────────────────────────────── */

static int mkdir_p(const char *path) {
    char buf[CC_PATH];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return -1;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
    struct stat st;
    return stat(buf, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
}

static int cache_root(char *out, size_t cap) {
    const char *dir = getenv("IRON_CACHE_DIR");
    int w;
    if (dir && *dir) {
        w = snprintf(out, cap, "%s/c", dir);
    } else {
        const char *home = iron_toolchain_home_dir();
        if (!home) return -1;
        w = snprintf(out, cap, "%s/.iron/cache/c", home);
    }
    return w > 0 && (size_t)w < cap ? 0 : -1;
}

static void free_list(char **list) {
    for (ptrdiff_t i = 0; i < arrlen(list); i++) free(list[i]);
    arrfree(list);
}

/* Reads a manifest: its object digest and dependency list. */
static bool read_manifest(const char *path, char obj[33], char ***deps_out) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    bool ok = false;
    char **deps = NULL;
    obj[0] = '\0';
    int lineno = 0;
    while ((len = getline(&line, &cap, f)) > 0) {
        if (line[len - 1] == '\n') line[--len] = '\0';
        if (lineno++ == 0) {
            if (strcmp(line, CC_MANIFEST_MAGIC) != 0) break;
            ok = true;
        } else if (strncmp(line, "obj ", 4) == 0 && len == 36) {
            memcpy(obj, line + 4, 33);
        } else if (strncmp(line, "dep ", 4) == 0) {
            arrput(deps, strdup(line + 4));
        } else {
            ok = false;
            break;
        }
    }
    free(line);
    fclose(f);
    if (!ok || !obj[0]) {
        free_list(deps);
        return false;
    }
    if (deps_out) *deps_out = deps;
    else free_list(deps);
    return true;
}

static bool write_manifest(const char *dir, const char *ukey, const char *dkey, char **deps) {
    char tmp[CC_PATH], path[CC_PATH];
    static unsigned seq = 0;
    snprintf(tmp, sizeof(tmp), "%s/tmp-%ld-%u.m", dir, (long)getpid(), seq++);
    snprintf(path, sizeof(path), "%s/%s.m", dir, ukey);
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    fprintf(f, "%s\nobj %s\n", CC_MANIFEST_MAGIC, dkey);
    for (ptrdiff_t i = 0; i < arrlen(deps); i++) fprintf(f, "dep %s\n", deps[i]);
    bool ok = fclose(f) == 0;
    if (ok) ok = rename(tmp, path) == 0;
    if (!ok) unlink(tmp);
    return ok;
}

static bool nonempty_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}

/* Looks the unit up; on a hit fills u->obj / u->err and marks the entry used. */
static bool lookup(const char *dir, const char *ukey, IronCcUnit *u) {
    char mpath[CC_PATH], recorded[33], dkey[33];
    char **deps = NULL;
    snprintf(mpath, sizeof(mpath), "%s/%s.m", dir, ukey);
    if (!read_manifest(mpath, recorded, &deps)) return false;
    bool hit = deps_key(deps, dkey);
    if (hit) {
        snprintf(u->obj, sizeof(u->obj), "%s/%s-%s.o", dir, ukey, dkey);
        hit = access(u->obj, R_OK) == 0;
    }
    if (hit) {
        snprintf(u->err, sizeof(u->err), "%s/%s-%s.e", dir, ukey, dkey);
        if (access(u->err, R_OK) != 0) u->err[0] = '\0';
        /* The manifest's time is the entry's last use (see prune); the
         * object keeps its own, which a macOS debug map records. */
        if (strcmp(recorded, dkey) != 0) write_manifest(dir, ukey, dkey, deps);
        else utimes(mpath, NULL);
    } else {
        u->obj[0] = '\0';
    }
    free_list(deps);
    return hit;
}

/* The prerequisites of the one rule in a clang -MD file. */
static bool parse_depfile(const char *path, char ***out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *text = NULL;
    size_t len = 0, cap = 0;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (len + got + 1 > cap) {
            cap = (len + got + 1) * 2;
            char *grown = realloc(text, cap);
            if (!grown) { free(text); fclose(f); return false; }
            text = grown;
        }
        memcpy(text + len, buf, got);
        len += got;
    }
    fclose(f);
    if (!text) return false;
    text[len] = '\0';
    /* The target is our own temporary object path, which has no colon. */
    char *p = strchr(text, ':');
    if (!p) { free(text); return false; }
    p++;
    char **deps = NULL;
    char *tok = malloc(len + 1);
    size_t tl = 0;
    for (;;) {
        char c = *p;
        bool end = c == '\0';
        if (!end && c == '\\' && (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n'))) {
            p += p[1] == '\n' ? 2 : 3;
            c = ' ';
        } else if (!end && c == '\\' && (p[1] == ' ' || p[1] == '#' || p[1] == '\\')) {
            tok[tl++] = p[1];
            p += 2;
            continue;
        } else if (!end && c == '$' && p[1] == '$') {
            tok[tl++] = '$';
            p += 2;
            continue;
        } else if (!end) {
            p++;
        }
        if (end || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (tl > 0) {
                tok[tl] = '\0';
                arrput(deps, strdup(tok));
                tl = 0;
            }
            if (end) break;
            continue;
        }
        tok[tl++] = c;
    }
    free(tok);
    free(text);
    *out = deps;
    return true;
}

/* ── Expiry ───────────────────────────────────────────────────────────── */

/* At most hourly: removes manifests unused for CC_RETAIN_SECONDS, objects
 * and messages older than that which their manifest no longer names, and
 * temporary files left by a build that was killed. */
static void prune(const char *root) {
    char stamp[CC_PATH];
    snprintf(stamp, sizeof(stamp), "%s/.last-prune", root);
    time_t now = time(NULL);
    struct stat st;
    if (stat(stamp, &st) == 0 && st.st_mtime <= now && now - st.st_mtime < CC_PRUNE_INTERVAL) return;
    int fd = open(stamp, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return;
    close(fd);
    utimes(stamp, NULL);

    DIR *r = opendir(root);
    if (!r) return;
    struct dirent *de;
    while ((de = readdir(r)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char dir[CC_PATH];
        snprintf(dir, sizeof(dir), "%s/%s", root, de->d_name);
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        DIR *d = opendir(dir);
        if (!d) continue;
        char **names = NULL;
        struct dirent *fe;
        while ((fe = readdir(d)) != NULL)
            if (fe->d_name[0] != '.') arrput(names, strdup(fe->d_name));
        closedir(d);
        /* Manifests first, so their entries' objects go in the same pass. */
        for (int pass = 0; pass < 2; pass++) {
            for (ptrdiff_t i = 0; i < arrlen(names); i++) {
                const char *name = names[i];
                size_t nl = strlen(name);
                char path[CC_PATH];
                snprintf(path, sizeof(path), "%s/%s", dir, name);
                if (stat(path, &st) != 0) continue;
                bool old = now - st.st_mtime > CC_RETAIN_SECONDS;
                if (pass == 0) {
                    if (strncmp(name, "tmp-", 4) == 0 && now - st.st_mtime > 24 * 3600) unlink(path);
                    else if (nl == 34 && strcmp(name + 32, ".m") == 0 && old) unlink(path);
                } else if (nl == 67 && name[32] == '-' && (strcmp(name + 65, ".o") == 0 ||
                                                         strcmp(name + 65, ".e") == 0) && old) {
                    char mpath[CC_PATH], recorded[33];
                    snprintf(mpath, sizeof(mpath), "%s/%.32s.m", dir, name);
                    if (!read_manifest(mpath, recorded, NULL) || strncmp(recorded, name + 33, 32) != 0)
                        unlink(path);
                }
            }
        }
        free_list(names);
    }
    closedir(r);
}

/* ── Compilation ──────────────────────────────────────────────────────── */

typedef struct {
    int unit;
    pid_t pid;
    bool started, done, failed;
    long long since;      /* when the compilation began */
    char base[CC_PATH];   /* <dir>/tmp-<pid>-<n>; + .o .d .e */
} CcJob;

static bool start_job(CcJob *j, const char *clang, const char *const *flags, int nflags,
                      const IronCcUnit *u) {
    char obj[CC_PATH], dep[CC_PATH], err[CC_PATH];
    snprintf(obj, sizeof(obj), "%s.o", j->base);
    snprintf(dep, sizeof(dep), "%s.d", j->base);
    snprintf(err, sizeof(err), "%s.e", j->base);
    const char **argv = malloc(sizeof(*argv) * (size_t)(nflags + 12));
    if (!argv) return false;
    int a = 0;
    argv[a++] = clang;
    for (int i = 0; i < nflags; i++) argv[a++] = flags[i];
    argv[a++] = "-MD";
    argv[a++] = "-MF";
    argv[a++] = dep;
    argv[a++] = "-c";
    argv[a++] = u->src;
    argv[a++] = "-o";
    argv[a++] = obj;
    argv[a] = NULL;
    int efd = open(err, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (efd < 0) { free(argv); return false; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, efd, STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, efd);
    j->since = iron_cc_now_ns();
    int rc = posix_spawnp(&j->pid, clang, &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(efd);
    free(argv);
    j->started = true;
    if (rc != 0) {
        j->done = j->failed = true;
        return false;
    }
    return true;
}

static void remove_job_files(const CcJob *j) {
    static const char *const ext[] = { ".o", ".d", ".e" };
    for (int k = 0; k < 3; k++) {
        char p[CC_PATH];
        snprintf(p, sizeof(p), "%s%s", j->base, ext[k]);
        unlink(p);
    }
}

/* Moves a finished compilation into the cache, or keeps it as this build's
 * own object when its dependencies cannot be recorded. */
static void publish(const char *dir, const char *ukey, const CcJob *j, IronCcUnit *u) {
    char obj[CC_PATH], dep[CC_PATH], err[CC_PATH];
    snprintf(obj, sizeof(obj), "%s.o", j->base);
    snprintf(dep, sizeof(dep), "%s.d", j->base);
    snprintf(err, sizeof(err), "%s.e", j->base);
    bool has_err = nonempty_file(err);
    char **all = NULL, **deps = NULL;
    bool ok = parse_depfile(dep, &all);
    unlink(dep);
    for (ptrdiff_t i = 0; ok && i < arrlen(all); i++) {
        /* The program's own path is a fresh temporary name: its content is
         * already in the unit key. */
        if (u->program && strcmp(all[i], u->src) == 0) continue;
        if (all[i][0] != '/' || strchr(all[i], '\n')) ok = false;
        else arrput(deps, strdup(all[i]));
    }
    free_list(all);
    /* The digests are of the files as they are now. One that changed since
     * the compilation began may not be what clang read: the object is this
     * build's own then, and is not kept. */
    for (ptrdiff_t i = 0; ok && i < arrlen(deps); i++)
        ok = iron_cc_unchanged_since(deps[i], j->since);
    char dkey[33];
    if (ok) ok = deps_key(deps, dkey);
    if (ok) {
        char fobj[CC_PATH], ferr[CC_PATH];
        snprintf(fobj, sizeof(fobj), "%s/%s-%s.o", dir, ukey, dkey);
        snprintf(ferr, sizeof(ferr), "%s/%s-%s.e", dir, ukey, dkey);
        /* Messages first: an object in place implies its messages are. */
        if (has_err ? rename(err, ferr) == 0 : (unlink(err), true)) {
            if (rename(obj, fobj) == 0) {
                snprintf(u->obj, sizeof(u->obj), "%s", fobj);
                snprintf(u->err, sizeof(u->err), "%s", has_err ? ferr : "");
                u->temporary = false;
                write_manifest(dir, ukey, dkey, deps);
                free_list(deps);
                return;
            }
            if (has_err) unlink(ferr);
            has_err = false;
        }
    }
    free_list(deps);
    snprintf(u->obj, sizeof(u->obj), "%s", obj);
    snprintf(u->err, sizeof(u->err), "%s", has_err ? err : "");
    if (!has_err) unlink(err);
    u->temporary = true;
}

static int job_cap(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    return (int)n;
}

/* Starts queued jobs while fewer than `cap` run; returns the number running. */
static int fill(CcJob *jobs, int njobs, int *running, int cap, const char *clang,
                const char *const *flags, int nflags, IronCcUnit *units, bool *failed) {
    for (int i = 0; i < njobs && *running < cap && !*failed; i++) {
        if (jobs[i].started) continue;
        if (start_job(&jobs[i], clang, flags, nflags, &units[jobs[i].unit])) (*running)++;
        else *failed = true;
    }
    return *running;
}

static void wait_one(CcJob *jobs, int njobs, int *running, bool *failed) {
    int status;
    pid_t pid = waitpid(-1, &status, 0);
    if (pid < 0) {
        if (errno == EINTR) return;
        /* No children left: whatever is still marked running is lost. */
        for (int i = 0; i < njobs; i++)
            if (jobs[i].started && !jobs[i].done) jobs[i].done = jobs[i].failed = true;
        *running = 0;
        *failed = true;
        return;
    }
    for (int i = 0; i < njobs; i++) {
        if (!jobs[i].started || jobs[i].done || jobs[i].pid != pid) continue;
        jobs[i].done = true;
        jobs[i].failed = !WIFEXITED(status) || WEXITSTATUS(status) != 0;
        if (jobs[i].failed) *failed = true;
        (*running)--;
        return;
    }
}

static void replay(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[8192];
    size_t got;
    fflush(stderr);
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, got, stderr);
    fclose(f);
    fflush(stderr);
}

int iron_cc_cache_objects(const char *clang, const char *const *flags, int nflags,
                          IronCcUnit *units, int n, bool verbose) {
    if (!iron_cc_cache_enabled() || n <= 0) return -1;
    char root[CC_PATH], fkey[33], dir[CC_PATH];
    if (cache_root(root, sizeof(root)) != 0) return -1;
    if (!flags_key(clang, flags, nflags, fkey)) return -1;
    if (snprintf(dir, sizeof(dir), "%s/%s", root, fkey) >= (int)sizeof(dir) || mkdir_p(dir) != 0) {
        if (verbose) fprintf(stderr, "note: C object cache unavailable at %s; compiling every source\n", root);
        return -1;
    }
    /* A build that asked for its key first has read the files already. */
    if (!s_memo_shared) {
        shfree(s_memo);
        sh_new_strdup(s_memo);
    }
    prune(root);

    char (*ukeys)[33] = calloc((size_t)n, sizeof(*ukeys));
    CcJob *jobs = calloc((size_t)n, sizeof(*jobs));
    if (!ukeys || !jobs) { free(ukeys); free(jobs); return -1; }
    int hits = 0, njobs = 0, running = 0, cap = job_cap(), lock_fd = -1;
    bool failed = false, shared_miss = false;
    static unsigned seq = 0;

    for (int i = 0; i < n; i++) {
        units[i].obj[0] = units[i].err[0] = '\0';
        units[i].temporary = false;
        if (!unit_key(fkey, &units[i], ukeys[i])) failed = true;
    }
    bool writable = access(dir, W_OK) == 0;
    /* The program's own object first and without the lock: it is this
     * build's alone, and compiles while other builds hold the lock. */
    for (int pass = 0; pass < 2 && !failed; pass++) {
        for (int i = 0; i < n; i++) {
            if (units[i].program != (pass == 0) || units[i].obj[0]) continue;
            if (lookup(dir, ukeys[i], &units[i])) { hits++; continue; }
            if (pass == 1) { shared_miss = true; continue; }
            if (!writable) { failed = true; break; }
            CcJob *j = &jobs[njobs++];
            j->unit = i;
            snprintf(j->base, sizeof(j->base), "%s/tmp-%ld-%u", dir, (long)getpid(), seq++);
        }
        if (pass == 0) fill(jobs, njobs, &running, cap, clang, flags, nflags, units, &failed);
    }
    if (shared_miss && !failed) {
        if (!writable) failed = true;
        char lpath[CC_PATH];
        snprintf(lpath, sizeof(lpath), "%s/lock", dir);
        if (!failed) lock_fd = open(lpath, O_RDWR | O_CREAT, 0644);
        if (lock_fd >= 0) {
            while (flock(lock_fd, LOCK_EX) != 0 && errno == EINTR) {}
        }
        /* A build that held the lock may have compiled them meanwhile. */
        for (int i = 0; i < n && !failed; i++) {
            if (units[i].program || units[i].obj[0]) continue;
            if (lookup(dir, ukeys[i], &units[i])) { hits++; continue; }
            CcJob *j = &jobs[njobs++];
            j->unit = i;
            snprintf(j->base, sizeof(j->base), "%s/tmp-%ld-%u", dir, (long)getpid(), seq++);
        }
    }
    for (;;) {
        fill(jobs, njobs, &running, cap, clang, flags, nflags, units, &failed);
        if (running == 0) break;
        wait_one(jobs, njobs, &running, &failed);
    }
    if (!failed) {
        for (int k = 0; k < njobs; k++) publish(dir, ukeys[jobs[k].unit], &jobs[k], &units[jobs[k].unit]);
    } else {
        for (int k = 0; k < njobs; k++) remove_job_files(&jobs[k]);
    }
    if (lock_fd >= 0) {
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
    }
    if (!s_memo_shared) {
        shfree(s_memo);
        s_memo = NULL;
    }
    int compiled = njobs;
    free(ukeys);
    free(jobs);
    if (failed) {
        iron_cc_cache_done(units, n);
        if (verbose) fprintf(stderr, "note: C object cache: a compilation failed; compiling every source\n");
        return -1;
    }
    for (int i = 0; i < n; i++)
        if (units[i].err[0]) replay(units[i].err);
    if (verbose)
        fprintf(stderr, "note: C object cache: %d reused, %d compiled (%s)\n", hits, compiled, dir);
    return 0;
}

void iron_cc_cache_done(IronCcUnit *units, int n) {
    for (int i = 0; i < n; i++) {
        if (units[i].temporary && units[i].obj[0]) unlink(units[i].obj);
        const char *slash = strrchr(units[i].err, '/');
        if (slash && strncmp(slash + 1, "tmp-", 4) == 0) unlink(units[i].err);
        units[i].obj[0] = units[i].err[0] = '\0';
        units[i].temporary = false;
    }
}

/* ── Build key (cc_cache.h) ───────────────────────────────────────────── */

#define CC_KEY_MAGIC "iron-build-key 1"
/* Files larger than this (the shared libraries of an ml backend) are
 * identified by size and modification time instead of content. */
#define CC_KEY_CONTENT_MAX (32LL << 20)

/* Environment variables that change what a link produces or finds. */
static const char *const k_link_env[] = { "LIBRARY_PATH", "LD_RUN_PATH", NULL };

/* Adds a file's path and identity; false when it is not a readable file. */
static bool h_file(IlspSha256Ctx *c, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    h_str(c, path);
    if ((long long)st.st_size <= CC_KEY_CONTENT_MAX) {
        uint8_t d[32];
        if (!file_digest(path, d)) return false;
        h_str(c, "content");
        ilsp_sha256_update(c, d, 32);
    } else {
        h_str(c, "stat");
        h_i64(c, (long long)st.st_size);
        h_i64(c, (long long)st.st_mtime);
        h_i64(c, CC_MTIME_NS(st));
    }
    return true;
}

static const IronCcUnit *key_program(const IronCcUnit *units, int n) {
    for (int i = 0; i < n; i++)
        if (units[i].program) return &units[i];
    return NULL;
}

/* The program's C as the command names it. */
static const char *program_path(const IronCcUnit *program) {
    return program->whole ? program->whole : program->src;
}

static bool is_regular(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* The command: compiler, host, environment and every argument, with the
 * output's name left out and the program's C taken by content. */
static bool command_key(const char *clang, const char *const *argv, int argc,
                        const char *output, const IronCcUnit *units, int n, char out[33]) {
    const IronCcUnit *program = key_program(units, n);
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    h_str(&c, CC_KEY_MAGIC);
    h_str(&c, IRON_TOOLCHAIN_VERSION);
    h_str(&c, iron_toolchain_host());
    h_str(&c, clang);
    struct stat st;
    if (stat(clang, &st) != 0) return false;
    h_i64(&c, (long long)st.st_size);
    h_i64(&c, (long long)st.st_mtime);
    h_i64(&c, CC_MTIME_NS(st));
    h_i64(&c, (long long)st.st_ino);
    h_str(&c, "--argv--");
    for (int i = 1; i < argc; i++) {
        if (argv[i] == output || strcmp(argv[i], output) == 0) {
            h_str(&c, "\x01(output)");
        } else if (program && strcmp(argv[i], program_path(program)) == 0) {
            uint8_t d[32];
            if (!file_digest(program_path(program), d)) return false;
            h_str(&c, "\x01(program)");
            ilsp_sha256_update(&c, d, 32);
            h_str(&c, program->key_path ? program->src : "");
        } else {
            h_str(&c, argv[i]);
            if (!hash_native_cpu(&c, clang, argv[i])) return false;
        }
    }
    /* A program cut into units is another program than the same C in one
     * file, and how it is cut depends on the compiler and IRON_C_UNITS. */
    for (int i = 0; i < n; i++) {
        uint8_t d[32];
        if (!units[i].program || !units[i].whole) continue;
        if (!file_digest(units[i].src, d)) return false;
        h_str(&c, "\x01(unit)");
        ilsp_sha256_update(&c, d, 32);
    }
    h_str(&c, "--env--");
    for (int i = 0; k_env[i]; i++) {
        h_str(&c, k_env[i]);
        h_str(&c, getenv(k_env[i]));
    }
    for (int i = 0; k_link_env[i]; i++) {
        h_str(&c, k_link_env[i]);
        h_str(&c, getenv(k_link_env[i]));
    }
    uint8_t d[32];
    ilsp_sha256_final(&c, d);
    hex32(d, out);
    return true;
}

/* The key: the command, every file the command names (sources, objects,
 * archives), every -l library found in a -L directory of the command, and
 * every file the compilations read. False when one of them is unreadable. */
static bool final_key(const char *ckey, const char *const *argv, int argc, const char *output,
                      const IronCcUnit *program, char **deps, char out[33]) {
    IlspSha256Ctx c;
    ilsp_sha256_init(&c);
    h_str(&c, ckey);
    const char **ldirs = NULL;
    bool ok = true;
    h_str(&c, "--files--");
    for (int i = 1; i < argc && ok; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-o") == 0) { i++; continue; }
        if (strcmp(a, "-L") == 0 && i + 1 < argc) { arrput(ldirs, argv[++i]); continue; }
        if (strncmp(a, "-L", 2) == 0) { arrput(ldirs, a + 2); continue; }
        if (a == output || strcmp(a, output) == 0) continue;
        if (program && strcmp(a, program_path(program)) == 0) continue;
        if (a[0] != '-') {
            if (is_regular(a)) ok = h_file(&c, a);
            continue;
        }
        /* A flag that names a file (-fsanitize-ignorelist=F, -Wl,F): each
         * part after a '=' or ',' that is a file counts with its content. */
        for (const char *p = a; *p && ok;) {
            size_t len = strcspn(p, "=,");
            if (p != a && len > 0 && len < CC_PATH) {
                char part[CC_PATH];
                memcpy(part, p, len);
                part[len] = '\0';
                if (is_regular(part)) ok = h_file(&c, part);
            }
            p += len;
            if (*p) p++;
        }
    }
    h_str(&c, "--libs--");
    for (int i = 1; i < argc && ok; i++) {
        const char *a = argv[i];
        if (strncmp(a, "-l", 2) != 0 || !a[2]) continue;
        static const char *const ext[] = { "so", "dylib", "a", NULL };
        bool found = false;
        for (ptrdiff_t d = 0; d < arrlen(ldirs) && !found; d++) {
            for (int e = 0; ext[e] && !found; e++) {
                char path[CC_PATH];
                if (snprintf(path, sizeof(path), "%s/lib%s.%s", ldirs[d], a + 2, ext[e])
                        >= (int)sizeof(path)) continue;
                if (!is_regular(path)) continue;
                found = true;
                ok = h_file(&c, path);
            }
        }
        /* Not in a -L directory: a library of the system, which the
         * toolchain and host in the command key stand for. */
        if (!found) h_str(&c, a);
    }
    arrfree(ldirs);
    h_str(&c, "--deps--");
    for (ptrdiff_t i = 0; i < arrlen(deps) && ok; i++) ok = h_file(&c, deps[i]);
    if (!ok) return false;
    uint8_t d[32];
    ilsp_sha256_final(&c, d);
    hex32(d, out);
    return true;
}

static bool read_key_manifest(const char *path, char ***deps_out) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    bool ok = false, ended = false;
    char **deps = NULL;
    int lineno = 0;
    while ((len = getline(&line, &cap, f)) > 0) {
        if (line[len - 1] == '\n') line[--len] = '\0';
        if (lineno++ == 0) {
            if (strcmp(line, CC_KEY_MAGIC) != 0) break;
            ok = true;
        } else if (strcmp(line, "end") == 0) {
            ended = true;
        } else if (strncmp(line, "dep ", 4) == 0 && !ended) {
            arrput(deps, strdup(line + 4));
        } else {
            ok = false;
            break;
        }
    }
    free(line);
    fclose(f);
    if (!ok || !ended) {
        free_list(deps);
        return false;
    }
    *deps_out = deps;
    return true;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void memo_begin(void) {
    if (s_memo_shared) return;
    shfree(s_memo);
    sh_new_strdup(s_memo);
    s_memo_shared = true;
}

static void memo_end(void) {
    shfree(s_memo);
    s_memo = NULL;
    s_memo_shared = false;
}

bool iron_cc_build_key_known(const char *key_dir, const char *clang, const char *const *argv,
                             int argc, const char *output, const IronCcUnit *units, int n,
                             char key[33]) {
    const IronCcUnit *program = key_program(units, n);
    char ckey[33], mpath[CC_PATH];
    char **deps = NULL;
    memo_begin();
    bool ok = command_key(clang, argv, argc, output, units, n, ckey) &&
              snprintf(mpath, sizeof(mpath), "%s/%s.deps", key_dir, ckey) < (int)sizeof(mpath) &&
              read_key_manifest(mpath, &deps);
    if (ok) ok = final_key(ckey, argv, argc, output, program, deps, key);
    free_list(deps);
    /* The digests stay for the compilation and the record that follow. */
    return ok;
}

/* What the compilation of a unit's object read: the manifest beside the
 * object, true only when it still describes it. `each`, when given, sees
 * every file before its content is compared. */
static bool object_deps(const IronCcUnit *u, void (*each)(const char *path), char ***deps) {
    char mpath[CC_PATH], recorded[33], dkey[33];
    const char *dash = strrchr(u->obj, '-');
    size_t stem = dash ? (size_t)(dash - u->obj) : 0;
    if (u->temporary || !dash || strlen(dash) != 1 + 32 + 2 ||
        snprintf(mpath, sizeof(mpath), "%.*s.m", (int)stem, u->obj) >= (int)sizeof(mpath) ||
        !read_manifest(mpath, recorded, deps))
        return false;
    for (ptrdiff_t i = 0; each && i < arrlen(*deps); i++) each((*deps)[i]);
    return deps_key(*deps, dkey) && strncmp(dkey, dash + 1, 32) == 0;
}

bool iron_cc_cache_inputs(const IronCcUnit *units, int n, void (*each)(const char *path)) {
    bool ok = true;
    memo_begin();
    for (int i = 0; i < n && ok; i++) {
        char **deps = NULL;
        ok = object_deps(&units[i], each, &deps);
        free_list(deps);
    }
    memo_end();
    return ok;
}

bool iron_cc_build_key_record(const char *key_dir, const char *clang, const char *const *argv,
                              int argc, const char *output, const IronCcUnit *units, int n,
                              char key[33]) {
    const IronCcUnit *program = key_program(units, n);
    char ckey[33];
    char **deps = NULL;
    memo_begin();
    bool ok = command_key(clang, argv, argc, output, units, n, ckey);
    /* What each compilation read: the manifest beside the unit's object,
     * taken only when it still describes that object. */
    for (int i = 0; i < n && ok; i++) {
        char **unit_deps = NULL;
        ok = object_deps(&units[i], NULL, &unit_deps);
        if (ok) {
            for (ptrdiff_t k = 0; k < arrlen(unit_deps); k++) arrput(deps, unit_deps[k]);
            arrfree(unit_deps);
        } else {
            free_list(unit_deps);
        }
    }
    if (ok && arrlen(deps) > 1) qsort(deps, (size_t)arrlen(deps), sizeof(*deps), cmp_str);
    if (ok) {
        ptrdiff_t w = 0;
        for (ptrdiff_t i = 0; i < arrlen(deps); i++) {
            if (w > 0 && strcmp(deps[w - 1], deps[i]) == 0) free(deps[i]);
            else deps[w++] = deps[i];
        }
        if (deps) arrsetlen(deps, w);
        ok = final_key(ckey, argv, argc, output, program, deps, key);
    }
    if (ok) {
        char tmp[CC_PATH], path[CC_PATH];
        ok = mkdir_p(key_dir) == 0 &&
             snprintf(tmp, sizeof(tmp), "%s/tmp-%ld-%s.deps", key_dir, (long)getpid(), ckey)
                 < (int)sizeof(tmp) &&
             snprintf(path, sizeof(path), "%s/%s.deps", key_dir, ckey) < (int)sizeof(path);
        FILE *f = ok ? fopen(tmp, "w") : NULL;
        if (!f) ok = false;
        if (ok) {
            fprintf(f, "%s\n", CC_KEY_MAGIC);
            for (ptrdiff_t i = 0; i < arrlen(deps); i++) fprintf(f, "dep %s\n", deps[i]);
            fprintf(f, "end\n");
            ok = fclose(f) == 0 && rename(tmp, path) == 0;
            if (!ok) unlink(tmp);
        }
    }
    free_list(deps);
    memo_end();
    return ok;
}

bool iron_cc_build_key_passed(const char *key_dir, const char *key) {
    char path[CC_PATH];
    if (snprintf(path, sizeof(path), "%s/%s.pass", key_dir, key) >= (int)sizeof(path)) return false;
    return is_regular(path);
}

#endif /* !_WIN32 */
