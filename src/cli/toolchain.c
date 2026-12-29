/* toolchain.c: locate, verify and install the pinned C toolchain. See
 * toolchain.h for the lookup order and the rules. */
#include "cli/toolchain.h"
#include "cli/prereqs.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "lsp/store/sha256.h"
#include "util/os.h"

#ifdef _WIN32
  #include <process.h>
#else
  #include <spawn.h>
  #include <sys/wait.h>
  #ifdef __APPLE__
    #include <mach-o/dyld.h>
  #endif
  extern char **environ;
#endif
#include "util/io_record.h"   /* last: what is read here is recorded */

#define MANIFEST "toolchain.txt"

/* ── Small helpers ──────────────────────────────────────────────────────── */

/* Paths are built with '/'; cmd.exe (rmdir) reads a leading '/' as a
 * switch, so Windows paths handed to it are given backslashes. */
static void native_separators(char *p) {
#ifdef _WIN32
    for (; *p; p++) if (*p == '/') *p = '\\';
#else
    (void)p;
#endif
}

static int path_join(char *out, size_t cap, const char *a, const char *b) {
    int n = snprintf(out, cap, "%s/%s", a, b);
    if (!(n > 0 && (size_t)n < cap)) return -1;
    native_separators(out);
    return 0;
}

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

/* Directory containing this executable. */
static int self_dir(char *buf, size_t cap) {
#ifdef __APPLE__
    uint32_t size = (uint32_t)cap;
    if (_NSGetExecutablePath(buf, &size) != 0) return -1;
    { /* resolve a symlinked binary, like /proc/self/exe on Linux */
        char resolved[PATH_MAX];
        if (realpath(buf, resolved) != NULL && strlen(resolved) < cap)
            memcpy(buf, resolved, strlen(resolved) + 1);
    }
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if (n < 0) return -1;
    buf[n] = '\0';
#elif defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)cap);
    if (n == 0 || n >= (DWORD)cap) return -1;
#else
    return -1;
#endif
    char *last = strrchr(buf, '/');
#ifdef _WIN32
    char *lw = strrchr(buf, '\\');
    if (lw > last) last = lw;
#endif
    if (!last) return -1;
    *last = '\0';
    return 0;
}

static const char *home_dir(void) {
    const char *h = getenv("HOME");
#ifdef _WIN32
    if (!h || !*h) h = getenv("USERPROFILE");
#endif
    return (h && *h) ? h : NULL;
}

/* mkdir -p */
static int mkdir_p(const char *path) {
    char buf[4096];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return -1;
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char c = *p;
            *p = '\0';
            if (strlen(buf) > 0 && !(buf[1] == ':' && buf[2] == '\0'))
                if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
            *p = c;
        }
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* Run a program found on PATH (curl, tar, an installer) and return its
 * exit status, or -1 when it could not be started. */
int iron_toolchain_run(char *const argv[]) {
#ifdef _WIN32
    /* _spawnvp joins the arguments with spaces and nothing else, so one
     * that holds a space (a directory under "Program Files") would reach
     * the program as several: each is quoted first. */
    int argc = 0;
    while (argv[argc]) argc++;
    char **quoted = (char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!quoted) return -1;
    intptr_t rc = -1;
    bool ok = true;
    for (int i = 0; i < argc && ok; i++) {
        quoted[i] = iron_toolchain_quote_arg(argv[i]);
        ok = quoted[i] != NULL;
    }
    if (ok) rc = _spawnvp(_P_WAIT, argv[0], (const char *const *)quoted);
    for (int i = 0; i < argc; i++) free(quoted[i]);
    free(quoted);
    return rc < 0 ? -1 : (int)rc;
#else
    pid_t pid;
    if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0) return -1;
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

const char *iron_toolchain_sysroot(void) {
#ifdef __APPLE__
    static char path[4096];
    static int state = 0;   /* 0 unresolved, 1 found, -1 none */
    if (state == 0) {
        state = -1;
        const char *env = getenv("SDKROOT");
        if (env && *env && is_dir(env)) {
            snprintf(path, sizeof(path), "%s", env);
            state = 1;
        } else {
            FILE *p = popen("xcrun --show-sdk-path 2>/dev/null", "r");
            if (p) {
                if (fgets(path, sizeof(path), p)) {
                    path[strcspn(path, "\n")] = '\0';
                    if (path[0] && is_dir(path)) state = 1;
                }
                pclose(p);
            }
        }
        if (state < 0)
            fprintf(stderr, "warning: no macOS SDK found (install the Xcode command line tools or set SDKROOT)\n");
    }
    return state == 1 ? path : NULL;
#else
    return NULL;
#endif
}

const char *iron_toolchain_host(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return "macos-arm64";
#elif defined(__APPLE__)
    return "macos-x86_64";
#elif defined(__linux__) && defined(__aarch64__)
    return "linux-arm64";
#elif defined(__linux__)
    return "linux-x86_64";
#elif defined(_WIN32)
    return "windows-x86_64";
#else
    return "unknown";
#endif
}

static const char *pin_for_host(const char *host) {
    for (size_t i = 0; i < sizeof(IRON_TOOLCHAIN_PINS) / sizeof(IRON_TOOLCHAIN_PINS[0]); i++)
        if (strcmp(IRON_TOOLCHAIN_PINS[i].host, host) == 0) return IRON_TOOLCHAIN_PINS[i].sha256;
    return NULL;
}

/* ── Manifest ───────────────────────────────────────────────────────────── */

/* toolchain.txt:
 *   iron-toolchain 1
 *   llvm 23.1.2
 *   bundle 1
 *   host linux-x86_64
 * Returns 0 and fills tc->llvm/bundle/host, -1 when missing or malformed. */
static int read_manifest(IronToolchain *tc) {
    char path[4096];
    if (path_join(path, sizeof(path), tc->root, MANIFEST) != 0) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    tc->llvm[0] = tc->bundle[0] = tc->host[0] = '\0';
    bool header = false;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char key[32], val[128];
        if (sscanf(line, "%31s %127s", key, val) != 2) continue;
        if (strcmp(key, "iron-toolchain") == 0) header = strcmp(val, "1") == 0;
        else if (strcmp(key, "llvm") == 0) snprintf(tc->llvm, sizeof(tc->llvm), "%s", val);
        else if (strcmp(key, "bundle") == 0) snprintf(tc->bundle, sizeof(tc->bundle), "%s", val);
        else if (strcmp(key, "host") == 0) snprintf(tc->host, sizeof(tc->host), "%s", val);
    }
    fclose(f);
    return (header && tc->llvm[0] && tc->bundle[0]) ? 0 : -1;
}

static bool manifest_matches(const IronToolchain *tc) {
    return strcmp(tc->llvm, IRON_TOOLCHAIN_LLVM) == 0 &&
           strcmp(tc->bundle, IRON_TOOLCHAIN_BUNDLE) == 0;
}

const char *iron_toolchain_tool(const IronToolchain *tc, const char *name) {
    static char path[4096];
#ifdef _WIN32
    snprintf(path, sizeof(path), "%s\\bin\\%s.exe", tc->root, name);
#else
    snprintf(path, sizeof(path), "%s/bin/%s", tc->root, name);
#endif
    return path;
}

/* ── Candidate locations ────────────────────────────────────────────────── */

static int prefix_candidate(char *out, size_t cap) {
    char dir[4096];
    if (self_dir(dir, sizeof(dir)) != 0) return -1;
    /* <prefix>/bin/ironc -> <prefix>/lib/iron/toolchain */
    char *last = strrchr(dir, '/');
#ifdef _WIN32
    char *lw = strrchr(dir, '\\');
    if (lw > last) last = lw;
#endif
    if (!last) return -1;
    *last = '\0';
    return path_join(out, cap, dir, "lib/iron/toolchain");
}

static int home_candidate(char *out, size_t cap) {
    const char *home = home_dir();
    if (!home) return -1;
    int n = snprintf(out, cap, "%s/.iron/toolchain/%s", home, IRON_TOOLCHAIN_VERSION);
    if (!(n > 0 && (size_t)n < cap)) return -1;
    native_separators(out);
    return 0;
}

/* Check one directory. Returns 1 when it holds an acceptable bundle (tc
 * filled), 0 when there is nothing there, -1 when there is a bundle that
 * is refused (reason printed). */
static int probe(IronToolchain *tc, const char *dir, IronToolchainSource source) {
    snprintf(tc->root, sizeof(tc->root), "%s", dir);
    tc->source = source;
    if (!is_dir(dir)) return 0;
    if (read_manifest(tc) != 0) {
        if (source == IRON_TOOLCHAIN_FROM_ENV) {
            fprintf(stderr, "error: IRON_TOOLCHAIN='%s' has no %s manifest\n", dir, MANIFEST);
            return -1;
        }
        return 0;
    }
    if (!manifest_matches(tc)) {
        if (source == IRON_TOOLCHAIN_FROM_ENV) {
            fprintf(stderr, "warning: IRON_TOOLCHAIN='%s' is llvm %s bundle %s; this compiler was built for "
                            "llvm %s bundle %s\n", dir, tc->llvm, tc->bundle,
                    IRON_TOOLCHAIN_LLVM, IRON_TOOLCHAIN_BUNDLE);
        } else {
            fprintf(stderr, "error: the toolchain at %s is llvm %s bundle %s; this compiler needs "
                            "llvm %s bundle %s\n", dir, tc->llvm, tc->bundle,
                    IRON_TOOLCHAIN_LLVM, IRON_TOOLCHAIN_BUNDLE);
            return -1;
        }
    }
#ifdef _WIN32
    const char *probe_tool = "clang-cl";
#else
    const char *probe_tool = "clang";
#endif
    if (!is_file(iron_toolchain_tool(tc, probe_tool))) {
        fprintf(stderr, "error: the toolchain at %s has no bin/%s\n", dir, probe_tool);
        return -1;
    }
    return 1;
}

/* ── Download and install ───────────────────────────────────────────────── */

/* Streamed: a LibTorch archive is gigabytes. */
static int sha256_file_hex(const char *path, char out_hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    IlspSha256Ctx ctx;
    ilsp_sha256_init(&ctx);
    static uint8_t buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) ilsp_sha256_update(&ctx, buf, n);
    bool err = ferror(f) != 0;
    fclose(f);
    if (err) return -1;
    uint8_t digest[32];
    ilsp_sha256_final(&ctx, digest);
    ilsp_sha256_hex(digest, out_hex);
    return 0;
}

static void remove_tree(const char *dir) {
    if (!is_dir(dir)) return;
#ifdef _WIN32
    char *argv[] = { "cmd", "/c", "rmdir", "/s", "/q", (char *)dir, NULL };
#else
    char *argv[] = { "rm", "-rf", (char *)dir, NULL };
#endif
    iron_toolchain_run(argv);
}

void iron_toolchain_remove_tree(const char *dir) { remove_tree(dir); }

int iron_toolchain_sha256_file(const char *path, char out_hex[65]) {
    return sha256_file_hex(path, out_hex);
}

static bool s_offline = false;

void iron_downloads_set_offline(void) { s_offline = true; }

bool iron_downloads_offline(void) {
    if (s_offline) return true;
    const char *e = getenv("IRON_OFFLINE");
    return e && *e && strcmp(e, "0") != 0;
}

/* Fetch with curl (or wget), resuming `out` when `resume`. Returns the
 * downloader's exit status, -1 when neither could be started; *missing is
 * set when the server answered that there is no such file (an HTTP error,
 * or a file:// path that does not exist). */
static int fetch(const char *url, const char *out, bool resume, bool quiet, bool *missing) {
    *missing = false;
    char *curl[16];
    int n = 0;
    curl[n++] = "curl";
    curl[n++] = quiet ? "-fsL" : "-fL";
    curl[n++] = "--retry";
    curl[n++] = "3";
    if (!quiet) curl[n++] = "--progress-bar";
    if (resume) { curl[n++] = "-C"; curl[n++] = "-"; }
    curl[n++] = "-o";
    curl[n++] = (char *)out;
    curl[n++] = (char *)url;
    curl[n] = NULL;
    int rc = iron_toolchain_run(curl);
    if (rc == 22 || rc == 37) *missing = true;   /* HTTP error; file:// not found */
    if (rc >= 0) return rc;
    /* No curl: wget is the other downloader found on minimal systems. */
    char *wget[10];
    n = 0;
    wget[n++] = "wget";
    wget[n++] = "-q";
    if (!quiet) wget[n++] = "--show-progress";
    if (resume) wget[n++] = "-c";
    wget[n++] = "-O";
    wget[n++] = (char *)out;
    wget[n++] = (char *)url;
    wget[n] = NULL;
    rc = iron_toolchain_run(wget);
    if (rc == 8) *missing = true;   /* the server answered with an error */
    return rc;
}

/* The expected hash: `pinned_sha`, or the one in the .sha256 sidecar. */
static int expected_sha(const char *pinned_sha, const char *sidecar_url, const char *file,
                        const char *name, char expected[65]) {
    expected[0] = '\0';
    if (pinned_sha && *pinned_sha) {
        snprintf(expected, 65, "%s", pinned_sha);
    } else if (sidecar_url) {
        char sidecar[4200];
        snprintf(sidecar, sizeof(sidecar), "%s.sha256-%d", file, (int)getpid());
        bool missing = false;
        int rc = fetch(sidecar_url, sidecar, false, true, &missing);
        FILE *f = rc == 0 ? fopen(sidecar, "r") : NULL;
        if (f) {
            if (fscanf(f, "%64s", expected) != 1) expected[0] = '\0';
            fclose(f);
        }
        unlink(sidecar);
        if (missing) return IRON_DOWNLOAD_MISSING;
        if (!expected[0]) {
            fprintf(stderr, "error: could not fetch the checksum for %s\n  %s\n", name, sidecar_url);
            return 1;
        }
    }
    for (char *q = expected; *q; q++) if (*q >= 'A' && *q <= 'F') *q = (char)(*q - 'A' + 'a');
    return 0;
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
#ifdef _WIN32
    const char *b = strrchr(path, '\\');
    if (b > s) s = b;
#endif
    return s ? s + 1 : path;
}

int iron_toolchain_download(const char *url, const char *file, const char *pinned_sha,
                            const char *sidecar_url, const char *label) {
    const char *name = base_name(file);
    char expected[65];
    int rc = expected_sha(pinned_sha, sidecar_url, file, name, expected);
    if (rc != 0) return rc;
    char hex[65] = "";
    /* Already downloaded and intact: nothing to fetch. */
    if (expected[0] && is_file(file) && sha256_file_hex(file, hex) == 0 && strcmp(hex, expected) == 0)
        return 0;
    unlink(file);
    char part[4200];
    snprintf(part, sizeof(part), "%s.part", file);
    native_separators(part);
    /* A partial download is continued, once; a part that is already
     * whole (the rename was interrupted) is taken as it is. */
    bool resumed = is_file(part);
    if (resumed && expected[0] && sha256_file_hex(part, hex) == 0 && strcmp(hex, expected) == 0) {
        if (rename(part, file) == 0) return 0;
    }
    fprintf(stderr, "iron: downloading %s%s\n  %s\n", label, resumed ? " (resuming)" : "", url);
    for (int attempt = 0; attempt < 2; attempt++) {
        bool missing = false;
        rc = fetch(url, part, resumed, false, &missing);
        if (rc != 0) {
            unlink(part);
            if (missing) {
                fprintf(stderr, "iron: %s is not published at %s\n", name, url);
                return IRON_DOWNLOAD_MISSING;
            }
            if (resumed) { resumed = false; continue; }   /* the server may not resume */
            fprintf(stderr, "error: download failed (%s); install curl or fetch %s by hand\n",
                    rc < 0 ? "neither curl nor wget found" : "the download exited with an error", url);
            return 1;
        }
        if (expected[0] && (sha256_file_hex(part, hex) != 0 || strcmp(hex, expected) != 0)) {
            unlink(part);
            if (resumed) { resumed = false; continue; }   /* a corrupt part: once more from the start */
            fprintf(stderr, "error: checksum mismatch for %s\n  expected %s\n  got      %s\n", name, expected, hex);
            return 1;
        }
        if (rename(part, file) != 0) {
            fprintf(stderr, "error: cannot move %s to %s: %s\n", part, file, strerror(errno));
            unlink(part);
            return 1;
        }
        return 0;
    }
    fprintf(stderr, "error: could not download %s\n", url);
    return 1;
}

/* Download an archive, verify it (against a pinned hash, or the hash in a
 * .sha256 sidecar published next to it) and unpack it into `dest` through
 * a staging directory next to dest, so a failed download never leaves a
 * half-installed directory behind. Returns 0 on success.
 *
 * Several ironc processes can install at once (parallel builds and tests
 * on a fresh machine, an editor next to a terminal). Each one downloads
 * into its own staging directory and publishes it with one rename; when
 * another process got there first the rename fails, the install already in
 * place is kept and the caller probes it. An install in use is never
 * deleted: a stale one is renamed aside before the new one moves in. */
int iron_toolchain_fetch_archive(const char *url, const char *archive_name,
                                 const char *pinned_sha, const char *sidecar_url,
                                 const char *dest, const char *label) {
    /* Work beside the destination so the final rename stays on one disk. */
    char parent[4096];
    snprintf(parent, sizeof(parent), "%s", dest);
    char *slash = strrchr(parent, '/');
#ifdef _WIN32
    char *bslash = strrchr(parent, '\\');
    if (bslash > slash) slash = bslash;
#endif
    if (!slash) return 1;
    *slash = '\0';
    char staging[4096], archive[4096], stale[4096];
    int pid = (int)getpid();
    snprintf(staging, sizeof(staging), "%s/.staging-%d-%s", parent, pid, archive_name);
    snprintf(archive, sizeof(archive), "%s/.download-%d-%s", parent, pid, archive_name);
    snprintf(stale, sizeof(stale), "%s.stale-%d", dest, pid);
    native_separators(staging);
    native_separators(archive);
    native_separators(stale);
    /* Something already at dest when we start is an unusable install the
     * caller rejected; one that appears later is another process's. */
    bool replace = is_dir(dest);
    remove_tree(staging);
    if (mkdir_p(staging) != 0) {
        fprintf(stderr, "error: cannot create %s: %s\n", staging, strerror(errno));
        return 1;
    }
    if (iron_toolchain_download(url, archive, pinned_sha, sidecar_url, label) != 0) {
        remove_tree(staging);
        return 1;
    }

    char *tar[] = { "tar", "-xzf", archive, "-C", staging, "--strip-components=1", NULL };
    int rc = iron_toolchain_run(tar);
    unlink(archive);
    if (rc != 0) {
        fprintf(stderr, "error: could not unpack %s (%s)\n", archive_name, rc < 0 ? "tar not found" : "tar failed");
        remove_tree(staging);
        return 1;
    }
    if (replace && rename(dest, stale) != 0) remove_tree(dest);
    if (rename(staging, dest) != 0) {
        int err = errno;
        remove_tree(staging);
        remove_tree(stale);
        if (is_dir(dest)) return 0;   /* another process installed it first */
        fprintf(stderr, "error: cannot move %s to %s: %s\n", staging, dest, strerror(err));
        return 1;
    }
    remove_tree(stale);
    return 0;
}

static int install(const char *dest) {
    const char *host = iron_toolchain_host();
    const char *sha = pin_for_host(host);
    if (!sha || !*sha) {
        fprintf(stderr, "error: no toolchain bundle is published for %s (llvm %s bundle %s)\n",
                host, IRON_TOOLCHAIN_LLVM, IRON_TOOLCHAIN_BUNDLE);
        return 1;
    }
    char archive_name[256];
    snprintf(archive_name, sizeof(archive_name), "iron-toolchain-%s-%s.tar.gz", IRON_TOOLCHAIN_VERSION, host);
    const char *base = getenv("IRON_TOOLCHAIN_URL");
    if (!base || !*base) base = IRON_TOOLCHAIN_URL;
    char url[1024], label[256];
    snprintf(url, sizeof(url), "%s%s", base, archive_name);
    snprintf(label, sizeof(label), "toolchain llvm %s bundle %s for %s", IRON_TOOLCHAIN_LLVM, IRON_TOOLCHAIN_BUNDLE, host);
    if (iron_toolchain_fetch_archive(url, archive_name, sha, NULL, dest, label) != 0) return 1;
    fprintf(stderr, "iron: toolchain installed at %s\n", dest);
    return 0;
}

/* ── Lookup ─────────────────────────────────────────────────────────────── */

static IronToolchain s_tc;
static int s_state = 0;   /* 0 unresolved, 1 found, -1 failed */

static int resolve(bool download) {
    char dir[4096];
    const char *env = getenv("IRON_TOOLCHAIN");
    if (env && *env) {
        int r = probe(&s_tc, env, IRON_TOOLCHAIN_FROM_ENV);
        if (r == 0) fprintf(stderr, "error: IRON_TOOLCHAIN='%s' is not a directory\n", env);
        return r == 1 ? 1 : -1;
    }
    if (prefix_candidate(dir, sizeof(dir)) == 0) {
        int r = probe(&s_tc, dir, IRON_TOOLCHAIN_FROM_PREFIX);
        if (r != 0) return r;
    }
    if (home_candidate(dir, sizeof(dir)) != 0) {
        fprintf(stderr, "error: cannot locate the Iron toolchain: HOME is not set\n");
        return -1;
    }
    int r = probe(&s_tc, dir, IRON_TOOLCHAIN_FROM_HOME);
    if (r != 0) return r;
    if (!download || iron_downloads_offline()) return 0;
    if (install(dir) != 0) return -1;
    r = probe(&s_tc, dir, IRON_TOOLCHAIN_FROM_HOME);
    if (r != 1) {
        fprintf(stderr, "error: the downloaded toolchain at %s is not usable\n", dir);
        return -1;
    }
    /* Say now, not at the first compile, that this system cannot run it. */
    if (!iron_prereqs_compiler_runs(&s_tc)) return -1;
    return 1;
}

const IronToolchain *iron_toolchain_get(bool download) {
    if (s_state == 0) {
        int r = resolve(download);
        if (r == 0) {
            fprintf(stderr, "error: the Iron toolchain (llvm %s bundle %s) is not installed; run `iron toolchain install`\n",
                    IRON_TOOLCHAIN_LLVM, IRON_TOOLCHAIN_BUNDLE);
            r = -1;
        }
        s_state = r;
    }
    return s_state == 1 ? &s_tc : NULL;
}

static const char *source_name(IronToolchainSource s) {
    switch (s) {
    case IRON_TOOLCHAIN_FROM_ENV:    return "IRON_TOOLCHAIN";
    case IRON_TOOLCHAIN_FROM_PREFIX: return "installed";
    case IRON_TOOLCHAIN_FROM_HOME:   return "user";
    }
    return "user";
}

void iron_toolchain_print_version(FILE *out) {
    IronToolchain tc;
    char dir[4096];
    const char *env = getenv("IRON_TOOLCHAIN");
    int r = 0;
    if (env && *env) {
        r = probe(&tc, env, IRON_TOOLCHAIN_FROM_ENV);
    } else {
        if (prefix_candidate(dir, sizeof(dir)) == 0) r = probe(&tc, dir, IRON_TOOLCHAIN_FROM_PREFIX);
        if (r == 0 && home_candidate(dir, sizeof(dir)) == 0) r = probe(&tc, dir, IRON_TOOLCHAIN_FROM_HOME);
    }
    if (r == 1)
        fprintf(out, "toolchain llvm %s bundle %s (%s, %s)\n", tc.llvm, tc.bundle, source_name(tc.source), tc.root);
    else
        fprintf(out, "toolchain llvm %s bundle %s (%s)\n", IRON_TOOLCHAIN_LLVM, IRON_TOOLCHAIN_BUNDLE,
                r == 0 ? "not installed; run `iron toolchain install`" : "refused");
}

/* ── `ironc toolchain` ──────────────────────────────────────────────────── */

int iron_toolchain_cmd(int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "info";
    if (strcmp(sub, "install") == 0) {
        char dir[4096];
        if (home_candidate(dir, sizeof(dir)) != 0) {
            fprintf(stderr, "error: HOME is not set\n");
            return 1;
        }
        IronToolchain tc;
        if (probe(&tc, dir, IRON_TOOLCHAIN_FROM_HOME) == 1) {
            fprintf(stderr, "iron: toolchain llvm %s bundle %s is already installed at %s\n",
                    tc.llvm, tc.bundle, tc.root);
            return iron_prereqs_compiler_runs(&tc) ? 0 : 1;
        }
        if (install(dir) != 0) return 1;
        if (probe(&tc, dir, IRON_TOOLCHAIN_FROM_HOME) != 1) {
            fprintf(stderr, "error: the downloaded toolchain at %s is not usable\n", dir);
            return 1;
        }
        return iron_prereqs_compiler_runs(&tc) ? 0 : 1;
    }
    if (strcmp(sub, "path") == 0) {
        const IronToolchain *tc = iron_toolchain_get(false);
        if (!tc) return 1;
        printf("%s\n", tc->root);
        return 0;
    }
    if (strcmp(sub, "check") == 0) {
        return iron_prereqs_check();
    }
    if (strcmp(sub, "info") == 0) {
        iron_toolchain_print_version(stdout);
        printf("host %s\n", iron_toolchain_host());
        const char *sha = pin_for_host(iron_toolchain_host());
        printf("archive %siron-toolchain-%s-%s.tar.gz\nsha256 %s\n", IRON_TOOLCHAIN_URL, IRON_TOOLCHAIN_VERSION,
               iron_toolchain_host(), (sha && *sha) ? sha : "(not published)");
        return 0;
    }
    fprintf(stderr, "usage: iron toolchain [info|path|install|check]\n");
    return 1;
}

/* ── Paths shared with the runtime bundles (rtbundle.c) ─────────────────── */

int iron_toolchain_prefix_dir(char *out, size_t cap) {
    char dir[4096];
    if (self_dir(dir, sizeof(dir)) != 0) return -1;
    /* <prefix>/bin/ironc -> <prefix> */
    char *last = strrchr(dir, '/');
#ifdef _WIN32
    char *lw = strrchr(dir, '\\');
    if (lw > last) last = lw;
#endif
    if (!last) return -1;
    *last = '\0';
    int n = snprintf(out, cap, "%s", dir);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

const char *iron_toolchain_home_dir(void) {
    return home_dir();
}
