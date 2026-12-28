/* ml_backend.c: find, check and install the ml backend package
 * (ml_backend.h). */
#include "cli/ml_backend.h"

#include "cli/toolchain.h"
#include "cli/version.h"
#include "util/os.h"  /* S_ISREG on Windows */
#include "stdlib/iron_ml_abi.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#include "util/io_record.h"   /* last: what is read here is recorded */

#ifndef IRON_ML_URL
/* Base URL of the bridge assets; the asset name is appended. */
#define IRON_ML_URL "https://github.com/victorl2/iron-lang/releases/download/" IRON_RELEASE_TAG "/"
#endif

static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

#ifndef _WIN32  /* only the installer uses it, and Windows has none yet */
static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
#endif

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = '\0';
}

/* ── libtorch.pin ───────────────────────────────────────────────────────── */

/* A download pinned by URL, SHA-256 and size in bytes. */
typedef struct {
    char version[64];
    char url[1024];
    char sha[65];
    long long size;
} Download;

/* What a CUDA package installs beside LibTorch's libraries from a wheel
 * NVIDIA publishes: the libraries LibTorch's archive holds only the front
 * of. One line of libtorch.pin per host and flavor,
 * <key> host flavor version url sha256 size, and one line of the
 * package's manifest, <key> version. */
typedef struct {
    const char *key;      /* the word of the pin line and of the manifest line */
    const char *name;     /* as messages name it */
    const char *wheel;    /* the directory of the libraries in the wheel */
    const char *prefix;   /* the libraries taken: file names that start so */
    const char *licence;  /* whose licence it comes under */
    const char *licence_url;
} Extra;

enum { EXTRA_CUDNN, EXTRA_NVRTC, EXTRA_COUNT };

static const Extra k_extras[EXTRA_COUNT] = {
    /* cuDNN (#2811): the archive ships only libcudnn.so.9, which loads the
     * rest of cuDNN by name from its own directory at first use. */
    { "cudnn", "cuDNN", "nvidia/cudnn/lib", "libcudnn", "cuDNN",
      "https://docs.nvidia.com/deeplearning/cudnn/latest/reference/eula.html" },
    /* NVRTC's builtins (#2835): the archive ships libnvrtc.so.13, which
     * compiles a kernel on the device at an operator's first use (prod,
     * det, lgamma, the special functions) and loads
     * libnvrtc-builtins.so.13.2 from its own directory to do it. Only
     * that library is taken; libnvrtc itself stays the archive's. */
    { "nvrtc", "NVRTC builtins", "nvidia/cu13/lib", "libnvrtc-builtins", "CUDA",
      "https://docs.nvidia.com/cuda/eula/index.html" },
};

/* A flavor pinned for this host: host flavor version url sha256 size,
 * and what its package installs with it, if anything (cuDNN, #2811;
 * NVRTC's builtins, #2835). */
typedef struct {
    char flavor[32];
    char version[64];
    char url[1024];
    char sha[65];
    long long size;
    Download extra[EXTRA_COUNT];  /* version is empty for a flavor without it */
} Pin;

static int read_pins(const char *lib_dir, const char *host, Pin *pins, int cap) {
    char path[4200];
    snprintf(path, sizeof(path), "%s/ml/libtorch.pin", lib_dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int n = 0;
    char line[2048];
    /* Extra lines, matched with their flavor once every line is read. */
    struct { char flavor[32]; int kind; Download d; } extra[16];
    int nextra = 0;
    while (fgets(line, sizeof(line), f)) {
        char h[64];
        Pin p;
        memset(&p, 0, sizeof(p));
        if (line[0] == '#') continue;
        int kind = -1;
        size_t kl = 0;
        for (int k = 0; k < EXTRA_COUNT; k++) {
            kl = strlen(k_extras[k].key);
            if (strncmp(line, k_extras[k].key, kl) == 0 && line[kl] == ' ') {
                kind = k;
                break;
            }
        }
        if (kind >= 0) {
            Download d;
            char fl[32];
            memset(&d, 0, sizeof(d));
            int got = sscanf(line + kl + 1, "%63s %31s %63s %1023s %64s %lld", h, fl, d.version, d.url, d.sha,
                             &d.size);
            if (got < 5 || strcmp(h, host) != 0 || nextra >= 16) continue;
            snprintf(extra[nextra].flavor, sizeof(extra[nextra].flavor), "%s", fl);
            extra[nextra].kind = kind;
            extra[nextra++].d = d;
            continue;
        }
        int got = sscanf(line, "%63s %31s %63s %1023s %64s %lld", h, p.flavor, p.version, p.url,
                         p.sha, &p.size);
        if (got < 5 || strcmp(h, host) != 0 || n >= cap) continue;
        pins[n++] = p;
    }
    fclose(f);
    for (int i = 0; i < nextra; i++)
        for (int j = 0; j < n; j++)
            if (strcmp(pins[j].flavor, extra[i].flavor) == 0) pins[j].extra[extra[i].kind] = extra[i].d;
    return n;
}

static const Pin *pin_named(const Pin *pins, int n, const char *flavor) {
    for (int i = 0; i < n; i++)
        if (strcmp(pins[i].flavor, flavor) == 0) return &pins[i];
    return NULL;
}

/* The major CUDA version a flavor's build needs from the driver: CUDA's
 * minor version compatibility runs a cuXY.Z build on any driver of CUDA
 * XY.0 or later (cu132 -> 13). 0 for cpu. */
static int flavor_cuda_major(const char *flavor) {
    if (strncmp(flavor, "cu", 2) != 0) return 0;
    int digits = atoi(flavor + 2);
    return digits >= 100 ? digits / 10 : digits >= 10 ? digits / 10 : digits;
}

/* ── Choosing the flavor ────────────────────────────────────────────────── */

static const char *s_choice = NULL;

void iron_ml_backend_set_choice(const char *choice) { s_choice = choice; }

/* What was asked for, and by whom: --ml-backend, IRON_ML_BACKEND (which
 * also carries iron.toml's [ml] backend), or nothing ("auto"). */
static const char *requested(const char **source) {
    if (s_choice && *s_choice) { *source = "--ml-backend"; return s_choice; }
    const char *env = getenv("IRON_ML_BACKEND");
    if (env && *env) { *source = "IRON_ML_BACKEND"; return env; }
    *source = NULL;
    return "auto";
}

/* The CUDA version of the NVIDIA driver (13000 for CUDA 13.0), 0 when
 * there is no driver. Asked of libcuda itself, so neither the CUDA
 * toolkit nor nvidia-smi is needed, and nothing is initialised. */
static int cuda_driver_version(void) {
#if defined(__linux__)
    void *h = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return 0;
    int (*get)(int *) = (int (*)(int *))dlsym(h, "cuDriverGetVersion");
    int v = 0;
    if (!get || get(&v) != 0) v = 0;
    dlclose(h);
    return v;
#else
    return 0;
#endif
}

typedef struct {
    const Pin *pin;
    char reason[320];
} Choice;

/* auto: the first CUDA flavor of the pin that the driver runs, else cpu. */
static void choose_auto(const Pin *pins, int n, Choice *c) {
    const Pin *cpu = pin_named(pins, n, "cpu");
    c->pin = cpu ? cpu : &pins[0];
    bool any_cuda = false;
    for (int i = 0; i < n; i++) any_cuda |= flavor_cuda_major(pins[i].flavor) > 0;
    if (!any_cuda) {
        snprintf(c->reason, sizeof(c->reason), "auto: %s has no CUDA build", iron_toolchain_host());
        return;
    }
    int v = cuda_driver_version();
    if (v <= 0) {
        snprintf(c->reason, sizeof(c->reason), "auto: no NVIDIA driver found");
        return;
    }
    for (int i = 0; i < n; i++) {
        int major = flavor_cuda_major(pins[i].flavor);
        if (major > 0 && v / 1000 >= major) {
            c->pin = &pins[i];
            snprintf(c->reason, sizeof(c->reason),
                     "auto: the NVIDIA driver supports CUDA %d.%d, which runs %s", v / 1000,
                     (v % 1000) / 10, pins[i].flavor);
            return;
        }
    }
    snprintf(c->reason, sizeof(c->reason),
             "auto: the NVIDIA driver supports CUDA %d.%d, older than the CUDA builds need", v / 1000,
             (v % 1000) / 10);
}

/* The pin of the requested flavor, or of auto's choice. -1 after printing
 * why when the request names no pinned flavor. */
static int choose(const char *lib_dir, const Pin *pins, int n, const char *want, const char *source,
                  Choice *c) {
    memset(c, 0, sizeof(*c));
    if (strcmp(want, "auto") == 0) {
        choose_auto(pins, n, c);
        return 0;
    }
    c->pin = pin_named(pins, n, want);
    if (!c->pin) {
        fprintf(stderr, "error: %s='%s' is neither a directory nor a flavor pinned for %s in "
                        "%s/ml/libtorch.pin (", source ? source : "the ml backend", want,
                iron_toolchain_host(), lib_dir);
        for (int i = 0; i < n; i++) fprintf(stderr, "%s%s", pins[i].flavor, ", ");
        fprintf(stderr, "or auto)\n");
        return -1;
    }
    snprintf(c->reason, sizeof(c->reason), "%s", source ? source : "requested");
    return 0;
}

/* ── Packages ───────────────────────────────────────────────────────────── */

static const char *home(void) { return iron_toolchain_home_dir(); }

static void package_name(char *out, size_t cap, const Pin *p) {
    snprintf(out, cap, "libtorch-%s-%s-abi%d", p->version, p->flavor, IRON_ML_ABI_VERSION);
}

static int ml_dir(char *out, size_t cap) {
    const char *h = home();
    if (!h) return -1;
    int n = snprintf(out, cap, "%s/.iron/ml", h);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static void package_dir(char *out, size_t cap, const char *dir, const Pin *p) {
    char name[256];
    package_name(name, sizeof(name), p);
    snprintf(out, cap, "%s/%s", dir, name);
}

typedef struct {
    bool header;
    int abi;
    char ops[64];
    char libtorch[64];
    char host[64];
    char flavor[32];
    char bridge[1024];
    char installed[1100];
    char extra[EXTRA_COUNT][64];  /* the version of each extra installed with the package, empty for none */
} Manifest;

static bool read_manifest(const char *root, Manifest *m) {
    memset(m, 0, sizeof(*m));
    m->abi = -1;
    char path[4200];
    snprintf(path, sizeof(path), "%s/manifest.txt", root);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[1200];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        char *sp = strchr(line, ' ');
        if (!sp) continue;
        *sp = '\0';
        const char *key = line, *val = sp + 1;
        if (strcmp(key, "iron-ml-backend") == 0) m->header = strcmp(val, "1") == 0;
        else if (strcmp(key, "bridge-abi") == 0) m->abi = atoi(val);
        else if (strcmp(key, "ops-digest") == 0) snprintf(m->ops, sizeof(m->ops), "%s", val);
        else if (strcmp(key, "libtorch") == 0) snprintf(m->libtorch, sizeof(m->libtorch), "%s", val);
        else if (strcmp(key, "host") == 0) snprintf(m->host, sizeof(m->host), "%s", val);
        else if (strcmp(key, "flavor") == 0) snprintf(m->flavor, sizeof(m->flavor), "%s", val);
        else if (strcmp(key, "bridge") == 0) snprintf(m->bridge, sizeof(m->bridge), "%s", val);
        else if (strcmp(key, "installed") == 0) snprintf(m->installed, sizeof(m->installed), "%s", val);
        else
            for (int k = 0; k < EXTRA_COUNT; k++)
                if (strcmp(key, k_extras[k].key) == 0) snprintf(m->extra[k], sizeof(m->extra[k]), "%s", val);
    }
    fclose(f);
    return true;
}

static bool same_libtorch(const char *have, const char *want) {
    size_t vl = strlen(want);
    return strncmp(have, want, vl) == 0 && (have[vl] == '\0' || have[vl] == '+');
}

enum { PKG_OK = 0, PKG_MISSING = 1, PKG_WRONG = 2, PKG_OTHER_OPS = 3 };

/* Check the package in root against what this compiler needs (pin NULL:
 * a package directory given by the user, whose LibTorch version, flavor
 * and extras are not checked; with_extras false: a package being
 * installed, before its extras). Says what is wrong in why. */
static int check_package_parts(const char *root, const Pin *pin, bool with_extras, char *why, size_t cap) {
    Manifest m;
    why[0] = '\0';
    if (!read_manifest(root, &m)) {
        snprintf(why, cap, "there is none in %s", root);
        return PKG_MISSING;
    }
    const char *host = iron_toolchain_host();
    if (!m.header || m.abi != IRON_ML_ABI_VERSION || strcmp(m.host, host) != 0 || !m.bridge[0]) {
        snprintf(why, cap, "the package in %s is for bridge ABI %d, %s; this compiler needs bridge ABI %d, %s",
                 root, m.abi, m.host[0] ? m.host : "?", IRON_ML_ABI_VERSION, host);
        return PKG_WRONG;
    }
    /* Packages built before the manifest named the operator digest are
     * still checked by the program itself when it starts (iron_ml.c). */
    if (m.ops[0] && strcmp(m.ops, IRON_ML_OPS_DIGEST) != 0) {
        snprintf(why, cap, "the bridge in %s implements operators %s; this compiler's are %s",
                 root, m.ops, IRON_ML_OPS_DIGEST);
        return PKG_OTHER_OPS;
    }
    if (pin && (!same_libtorch(m.libtorch, pin->version) ||
                (m.flavor[0] && strcmp(m.flavor, pin->flavor) != 0))) {
        snprintf(why, cap, "the package in %s holds LibTorch %s %s; this compiler pins LibTorch %s %s",
                 root, m.libtorch[0] ? m.libtorch : "?", m.flavor[0] ? m.flavor : "?", pin->version,
                 pin->flavor);
        return PKG_WRONG;
    }
    /* A CUDA package installs cuDNN (#2811) and NVRTC's builtins (#2835)
     * with it; one installed before, or with another version of either,
     * is reinstalled. */
    for (int k = 0; pin && with_extras && k < EXTRA_COUNT; k++) {
        const char *name = k_extras[k].name, *want = pin->extra[k].version;
        if (strcmp(m.extra[k], want) == 0) continue;
        if (!m.extra[k][0])
            snprintf(why, cap, "the package in %s has no %s; this compiler installs %s %s with it", root, name,
                     name, want);
        else
            snprintf(why, cap, "the package in %s holds %s %s; this compiler pins %s %s", root, name,
                     m.extra[k], name, want[0] ? want : "none");
        return PKG_WRONG;
    }
    char bridge[4200];
    snprintf(bridge, sizeof(bridge), "%s/%s", root, m.bridge);
    if (!is_file(bridge)) {
        snprintf(why, cap, "the package in %s has no bridge library %s", root, m.bridge);
        return PKG_WRONG;
    }
    return PKG_OK;
}

static int check_package(const char *root, const Pin *pin, char *why, size_t cap) {
    return check_package_parts(root, pin, true, why, cap);
}

static int fill(const char *root, IronMlBackend *out) {
    Manifest m;
    if (!read_manifest(root, &m)) return -1;
    snprintf(out->root, sizeof(out->root), "%s", root);
    snprintf(out->libtorch, sizeof(out->libtorch), "%s", m.libtorch);
    int n = snprintf(out->bridge, sizeof(out->bridge), "%s/%s", root, m.bridge);
    if (n < 0 || (size_t)n >= sizeof(out->bridge)) return -1;
    snprintf(out->lib_dir, sizeof(out->lib_dir), "%s", out->bridge);
    char *slash = strrchr(out->lib_dir, '/');
    if (slash) *slash = '\0';
    return 0;
}

static void size_text(char *out, size_t cap, long long bytes) {
    if (bytes <= 0) out[0] = '\0';
    else if (bytes >= 1000LL * 1000 * 1000) snprintf(out, cap, ", %.1f GB", (double)bytes / 1e9);
    else if (bytes >= 1000LL * 1000) snprintf(out, cap, ", %lld MB", (bytes + 500000) / 1000000);
    else snprintf(out, cap, ", %lld kB", (bytes + 500) / 1000);
}

/* ", cuDNN 9.26.0.51, 519 MB, NVRTC builtins 13.2.86, 47 MB" for a flavor
 * that installs both, one such part for each extra it installs, else "". */
static void extras_text(char *out, size_t cap, const Pin *p) {
    out[0] = '\0';
    for (int k = 0; k < EXTRA_COUNT; k++) {
        char size[32];
        size_t l = strlen(out);
        if (!p->extra[k].version[0] || l >= cap) continue;
        size_text(size, sizeof(size), p->extra[k].size);
        snprintf(out + l, cap - l, ", %s %s%s", k_extras[k].name, p->extra[k].version, size);
    }
}

/* ── Installing ─────────────────────────────────────────────────────────── */

#ifndef _WIN32

static int mkdir_p(const char *path) {
    char buf[4096];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return -1;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
    return is_dir(buf) ? 0 : -1;
}

static int downloads_dir(char *out, size_t cap) {
    const char *dir = getenv("IRON_CACHE_DIR");
    int n;
    if (dir && *dir) {
        n = snprintf(out, cap, "%s/downloads", dir);
    } else {
        const char *h = home();
        if (!h) return -1;
        n = snprintf(out, cap, "%s/.iron/cache/downloads", h);
    }
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* The file name of a URL, with %2B decoded ("+cpu.zip"). */
static void url_file_name(char *out, size_t cap, const char *url) {
    const char *s = strrchr(url, '/');
    s = s ? s + 1 : url;
    size_t o = 0;
    for (; *s && o + 1 < cap; s++) {
        if (s[0] == '%' && s[1] == '2' && (s[2] == 'B' || s[2] == 'b')) {
            out[o++] = '+';
            s += 2;
        } else {
            out[o++] = *s;
        }
    }
    out[o] = '\0';
}

static void bridge_asset(char *out, size_t cap, const Pin *p) {
    snprintf(out, cap, "iron-ml-bridge-%s-%s-%s-abi%d.tar.gz", IRON_VERSION_STRING,
             iron_toolchain_host(), p->flavor, IRON_ML_ABI_VERSION);
}

/* Unpack a zip archive into dir with whatever is there to do it: no zip
 * reader of our own. Returns 0, or 1 after printing why. */
static int unzip_into(const char *zip, const char *dir) {
    char *unzip[] = { "unzip", "-q", "-o", (char *)zip, "-d", (char *)dir, NULL };
    int rc = iron_toolchain_run(unzip);
    if (rc < 0) {
        char *bsdtar[] = { "bsdtar", "-xf", (char *)zip, "-C", (char *)dir, NULL };
        rc = iron_toolchain_run(bsdtar);
    }
#ifdef __APPLE__
    if (rc < 0) {
        char *ditto[] = { "ditto", "-x", "-k", (char *)zip, (char *)dir, NULL };
        rc = iron_toolchain_run(ditto);
    }
#endif
    if (rc < 0) {
        char *py[] = { "python3", "-m", "zipfile", "-e", (char *)zip, (char *)dir, NULL };
        rc = iron_toolchain_run(py);
    }
    if (rc != 0) {
        fprintf(stderr, "error: could not unpack %s (%s)\n", zip,
                rc < 0 ? "install unzip: neither unzip, bsdtar nor python3 was found" : "the archive is damaged");
        return 1;
    }
    return 0;
}

/* Remove what interrupted installs of this package left behind; called
 * with the package's lock held, so none of it is in use. */
static void sweep(const char *dir, const char *name) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    size_t nl = strlen(name);
    while ((e = readdir(d)) != NULL) {
        const char *n = e->d_name;
        size_t l = strlen(n);
        /* .staging-<pid>-<name>, and build_backend.sh's own
         * .staging-<pid>-<name>.stage.<pid> */
        bool staging = strncmp(n, ".staging-", 9) == 0 && l > nl && strstr(n, name) != NULL;
        bool stale = strncmp(n, name, nl) == 0 && strncmp(n + nl, ".stale-", 7) == 0;
        if (!staging && !stale) continue;
        char path[4400];
        snprintf(path, sizeof(path), "%s/%s", dir, n);
        iron_toolchain_remove_tree(path);
    }
    closedir(d);
}

/* One install at a time per package, across processes. */
static int lock_package(const char *dir, const char *name) {
    char path[4400];
    snprintf(path, sizeof(path), "%s/.%s.lock", dir, name);
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        fprintf(stderr, "error: cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "iron: waiting for another process installing %s ...\n", name);
        while (flock(fd, LOCK_EX) != 0 && errno == EINTR) {}
    }
    return fd;
}

static void unlock_package(int fd) {
    flock(fd, LOCK_UN);
    close(fd);
}

/* Build the bridge with lib/ml/build_backend.sh into `stage`, against the
 * LibTorch archive already downloaded and verified. */
static int build_from_source(const char *lib_dir, const Pin *p, const char *archive, const char *stage) {
    char script[4200];
    snprintf(script, sizeof(script), "%s/ml/build_backend.sh", lib_dir);
    if (!is_file(script)) {
        fprintf(stderr, "error: %s is missing; reinstall Iron\n", script);
        return 1;
    }
    fprintf(stderr, "iron: building the ml bridge from source (CMake and a C++20 compiler; "
                    "a few minutes)\n");
    char *argv[] = { "sh", script, "--flavor", (char *)p->flavor, "--archive", (char *)archive,
                     "--prefix", (char *)stage, NULL };
    int rc = iron_toolchain_run(argv);
    if (rc != 0) {
        fprintf(stderr, "error: building the ml bridge from source failed (%s %s)\n", script,
                rc < 0 ? "could not be started" : "exited with an error");
        return 1;
    }
    return 0;
}

static void append_line(const char *root, const char *line) {
    char path[4200];
    snprintf(path, sizeof(path), "%s/manifest.txt", root);
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s\n", line);
    fclose(f);
}

/* The library an extra must hold for the package to work, empty for
 * none in particular: the part of cuDNN its front loads first, and the
 * builtins of the CUDA version libnvrtc asks for by name
 * (libnvrtc-builtins.so.13.2 for 13.2.86). */
static void extra_required(char *out, size_t cap, int kind, const char *version) {
    out[0] = '\0';
    if (kind == EXTRA_NVRTC) {
        int major = 0, minor = 0;
        sscanf(version, "%d.%d", &major, &minor);
        snprintf(out, cap, "libnvrtc-builtins.so.%d.%d", major, minor);
    } else if (kind == EXTRA_CUDNN) {
        snprintf(out, cap, "libcudnn_graph.so.9");
    }
}

/* An extra of a CUDA package: NVRTC's builtins (#2835). LibTorch's CUDA
 * archive ships libnvrtc.so.13, which compiles a kernel on the device at
 * an operator's first use and loads libnvrtc-builtins by name from its
 * own directory to do it; the archive does not hold that library. NVIDIA
 * publishes it in a wheel on PyPI (the wheel's libnvrtc has the build id
 * of the archive's). The wheel is downloaded from there, never re-hosted,
 * checked against the pin, and the libraries of the extra's prefix go
 * beside LibTorch's in libtorch/lib, with NVIDIA's licence as
 * libtorch/<key>-License.txt. Of NVRTC's wheel only the builtins are
 * taken: libnvrtc itself stays the archive's. Returns 0, or 1 after
 * printing why. */
static int install_extra(const Pin *p, int kind, const char *dl, const char *stage) {
    const Extra *x = &k_extras[kind];
    const Download *c = &p->extra[kind];
    char name[512], wheel[4700], label[400], size[32], required[64];
    url_file_name(name, sizeof(name), c->url);
    snprintf(wheel, sizeof(wheel), "%s/%s", dl, name);
    size_text(size, sizeof(size), c->size);
    extra_required(required, sizeof(required), kind, c->version);
    fprintf(stderr, "iron: the %s package installs %s %s, NVIDIA's, under NVIDIA's %s licence "
                    "(%s)\n",
            p->flavor, x->name, c->version, x->licence, x->licence_url);
    snprintf(label, sizeof(label), "%s %s for %s %s from NVIDIA's wheel%s, once", x->name, c->version, p->flavor,
             iron_toolchain_host(), size);
    if (iron_toolchain_download(c->url, wheel, c->sha, NULL, label) != 0) return 1;

    char unpack[4700], lib[4800], dest[4800];
    snprintf(unpack, sizeof(unpack), "%s/.%s", stage, x->key);
    snprintf(lib, sizeof(lib), "%s/%s", unpack, x->wheel);
    snprintf(dest, sizeof(dest), "%s/libtorch/lib", stage);
    iron_toolchain_remove_tree(unpack);
    if (mkdir_p(unpack) != 0) {
        fprintf(stderr, "error: cannot create %s: %s\n", unpack, strerror(errno));
        return 1;
    }
    fprintf(stderr, "iron: unpacking %s %s ...\n", x->name, c->version);
    int rc = 1;
    if (unzip_into(wheel, unpack) != 0) goto out;
    DIR *d = opendir(lib);
    if (!d) {
        fprintf(stderr, "error: %s is not NVIDIA's %s wheel (no %s)\n", wheel, x->name, x->wheel);
        goto out;
    }
    struct dirent *e;
    int moved = 0;
    bool found = false;
    size_t pl = strlen(x->prefix);
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, x->prefix, pl) != 0) continue;
        char from[5200], to[5200];
        snprintf(from, sizeof(from), "%s/%s", lib, e->d_name);
        snprintf(to, sizeof(to), "%s/%s", dest, e->d_name);
        if (rename(from, to) != 0) {
            fprintf(stderr, "error: cannot move %s to %s: %s\n", from, to, strerror(errno));
            closedir(d);
            goto out;
        }
        found |= is_file(to) && (!required[0] || strcmp(e->d_name, required) == 0);
        moved++;
    }
    closedir(d);
    if (!found) {
        fprintf(stderr, "error: %s holds no %s: it is not the %s this package needs\n", wheel,
                required[0] ? required : x->prefix, x->name);
        goto out;
    }
    /* NVIDIA's licence, from <name>.dist-info/licenses/License.txt. */
    bool licence = false;
    d = opendir(unpack);
    while (d && (e = readdir(d)) != NULL) {
        size_t l = strlen(e->d_name);
        if (l < 10 || strcmp(e->d_name + l - 10, ".dist-info") != 0) continue;
        char from[5200], to[5200];
        snprintf(from, sizeof(from), "%s/%s/licenses/License.txt", unpack, e->d_name);
        snprintf(to, sizeof(to), "%s/libtorch/%s-License.txt", stage, x->key);
        if (rename(from, to) == 0) licence = true;
        else if (errno != ENOENT)
            fprintf(stderr, "warning: cannot keep the licence of %s %s: %s\n", x->name, from, strerror(errno));
    }
    if (d) closedir(d);
    if (!licence)
        fprintf(stderr, "warning: %s holds no licence text (<name>.dist-info/licenses/License.txt); %s "
                        "comes under NVIDIA's %s licence (%s)\n", wheel, x->name, x->licence, x->licence_url);
    char line[128];
    snprintf(line, sizeof(line), "%s %s", x->key, c->version);
    append_line(stage, line);
    fprintf(stderr, "iron: %s %s: %d %s beside LibTorch's\n", x->name, c->version, moved,
            moved == 1 ? "library" : "libraries");
    rc = 0;
out:
    iron_toolchain_remove_tree(unpack);
    return rc;
}

typedef enum { FROM_ANY, FROM_SOURCE } InstallFrom;

/* Install the package of `p` into its place in ~/.iron/ml. With `force`
 * an existing package is replaced even when it checks out. Returns 0, or
 * 1 after printing why. */
static int install(const char *lib_dir, const Pin *p, InstallFrom from, bool force) {
    char dir[4096], name[256], dest[4400], dl[4096];
    if (ml_dir(dir, sizeof(dir)) != 0 || downloads_dir(dl, sizeof(dl)) != 0) {
        fprintf(stderr, "error: HOME is not set: there is no ~/.iron/ml to install the ml backend in\n");
        return 1;
    }
    package_name(name, sizeof(name), p);
    package_dir(dest, sizeof(dest), dir, p);
    if (mkdir_p(dir) != 0 || mkdir_p(dl) != 0) {
        fprintf(stderr, "error: cannot create %s or %s: %s\n", dir, dl, strerror(errno));
        return 1;
    }
    int lock = lock_package(dir, name);
    if (lock < 0) return 1;
    char why[4600];
    if (!force && check_package(dest, p, why, sizeof(why)) == PKG_OK) {
        fprintf(stderr, "iron: %s is installed now (another process installed it)\n", name);
        unlock_package(lock);
        return 0;
    }
    sweep(dir, name);
    char stage[4600];
    snprintf(stage, sizeof(stage), "%s/.staging-%d-%s", dir, (int)getpid(), name);
    int rc = 1;
    char source[1400] = "installed source";

    bool from_source = from == FROM_SOURCE;
    char asset[256], bridge_file[4400] = "";
    bridge_asset(asset, sizeof(asset), p);
    if (!from_source) {
        const char *base = getenv("IRON_ML_URL");
        if (!base || !*base) {
            base = IRON_ML_URL;
            iron_release_asset_name(asset);
        }
        char url[1400], sidecar[1500], label[300];
        snprintf(url, sizeof(url), "%s%s", base, asset);
        snprintf(sidecar, sizeof(sidecar), "%s.sha256", url);
        snprintf(bridge_file, sizeof(bridge_file), "%s/%s", dl, asset);
        snprintf(label, sizeof(label), "the ml bridge (iron %s, %s, %s)", IRON_VERSION_STRING,
                 iron_toolchain_host(), p->flavor);
        int d = iron_toolchain_download(url, bridge_file, NULL, sidecar, label);
        if (d == IRON_DOWNLOAD_MISSING) {
            fprintf(stderr, "iron: no prebuilt ml bridge is published for iron %s (%s): this is "
                            "a development build\n", IRON_VERSION_STRING, asset);
            from_source = true;
        } else if (d != 0) {
            goto done;
        } else {
            snprintf(source, sizeof(source), "installed prebuilt %s", url);
        }
    }

    char archive_name[512], archive[4700], label[300], size[32];
    url_file_name(archive_name, sizeof(archive_name), p->url);
    snprintf(archive, sizeof(archive), "%s/%s", dl, archive_name);
    size_text(size, sizeof(size), p->size);
    snprintf(label, sizeof(label), "LibTorch %s %s for %s%s, once", p->version, p->flavor,
             iron_toolchain_host(), size);
    if (iron_toolchain_download(p->url, archive, p->sha, NULL, label) != 0) goto done;

    if (!from_source) {
        iron_toolchain_remove_tree(stage);
        if (mkdir_p(stage) != 0) {
            fprintf(stderr, "error: cannot create %s: %s\n", stage, strerror(errno));
            goto done;
        }
        fprintf(stderr, "iron: unpacking LibTorch %s %s ...\n", p->version, p->flavor);
        if (unzip_into(archive, stage) != 0) goto done;
        char lt[4700];
        snprintf(lt, sizeof(lt), "%s/libtorch/lib", stage);
        if (!is_dir(lt)) {
            fprintf(stderr, "error: %s is not a LibTorch distribution (no libtorch/lib)\n", archive);
            goto done;
        }
        char *tar[] = { "tar", "-xzf", bridge_file, "-C", stage, "--strip-components=1", NULL };
        int t = iron_toolchain_run(tar);
        if (t != 0) {
            fprintf(stderr, "error: could not unpack %s (%s)\n", bridge_file,
                    t < 0 ? "tar not found" : "tar failed");
            goto done;
        }
        int c = check_package_parts(stage, p, false, why, sizeof(why));
        if (c == PKG_OTHER_OPS) {
            /* The release's bridge, and a compiler built from other
             * sources of the same version. */
            fprintf(stderr, "iron: the published ml bridge for iron %s was built from other operator "
                            "tables than this compiler's (%s): this is a development build\n",
                    IRON_VERSION_STRING, IRON_ML_OPS_DIGEST);
            from_source = true;
            snprintf(source, sizeof(source), "installed source");
        } else if (c != PKG_OK) {
            fprintf(stderr, "error: the downloaded ml bridge %s does not fit: %s\n", asset, why);
            goto done;
        }
    }
    if (from_source) {
        iron_toolchain_remove_tree(stage);
        if (build_from_source(lib_dir, p, archive, stage) != 0) goto done;
        if (check_package_parts(stage, p, false, why, sizeof(why)) != PKG_OK) {
            fprintf(stderr, "error: the ml bridge built from source does not fit: %s\n", why);
            goto done;
        }
    }
    for (int k = 0; k < EXTRA_COUNT; k++)
        if (p->extra[k].version[0] && install_extra(p, k, dl, stage) != 0) goto done;
    append_line(stage, source);

    /* Publish: a package in use by a running program is moved aside, not
     * deleted under it. */
    char stale[4700];
    snprintf(stale, sizeof(stale), "%s.stale-%d", dest, (int)getpid());
    if (is_dir(dest) && rename(dest, stale) != 0) iron_toolchain_remove_tree(dest);
    if (rename(stage, dest) != 0) {
        fprintf(stderr, "error: cannot move %s to %s: %s\n", stage, dest, strerror(errno));
        goto done;
    }
    iron_toolchain_remove_tree(stale);
    fprintf(stderr, "iron: ml backend %s installed in %s (%s)\n", p->flavor, dest,
            strncmp(source, "installed prebuilt", 18) == 0 ? "prebuilt bridge" : "bridge built from source");
    rc = 0;
done:
    if (rc != 0) iron_toolchain_remove_tree(stage);
    unlock_package(lock);
    return rc;
}

#endif /* !_WIN32 */

static void how_to_install(const Pin *p) {
    if (p)
        fprintf(stderr, "  install it with: iron ml install %s\n"
                        "    (or select another with --ml-backend, IRON_ML_BACKEND or [ml] backend in iron.toml)\n",
                p->flavor);
    else
        fprintf(stderr, "  install a package with `iron ml install` and leave IRON_ML_BACKEND unset, or point\n"
                        "    it at a package directory\n");
    fprintf(stderr, "  `iron check` and the editor work without the backend.\n");
}

/* ── Lookup ─────────────────────────────────────────────────────────────── */

int iron_ml_backend_find(const char *lib_dir, IronMlBackend *out) {
    memset(out, 0, sizeof(*out));
    const char *host = iron_toolchain_host();
    Pin pins[8];
    int npins = read_pins(lib_dir, host, pins, 8);
    if (npins == 0) {
        fprintf(stderr,
                "error: the ml module has no backend for %s yet (the first targets are "
                "linux-x86_64 and macos-arm64; no LibTorch pin for this host in %s/ml/libtorch.pin)\n",
                host, lib_dir);
        return -1;
    }
    const char *source = NULL;
    const char *want = requested(&source);
    char why[4600];

    /* A package directory: used as it is, never installed into. */
    if (strchr(want, '/')) {
        int c = check_package(want, NULL, why, sizeof(why));
        if (c != PKG_OK) {
            fprintf(stderr, "error: `import ml` needs the ml backend package (LibTorch %s, bridge ABI %d, "
                            "%s), and %s (%s)\n", pins[0].version, IRON_ML_ABI_VERSION, host, why, source);
            how_to_install(NULL);
            return -1;
        }
        Manifest m;
        read_manifest(want, &m);
        if (!same_libtorch(m.libtorch, pins[0].version))
            fprintf(stderr, "warning: %s='%s' is built against LibTorch %s; this compiler pins "
                            "LibTorch %s\n", source, want, m.libtorch, pins[0].version);
        return fill(want, out);
    }

    Choice choice;
    if (choose(lib_dir, pins, npins, want, source, &choice) != 0) return -1;
    const Pin *p = choice.pin;
    char dir[4096], root[4400];
    if (ml_dir(dir, sizeof(dir)) != 0) {
        fprintf(stderr, "error: `import ml` needs the ml backend package, and HOME is not set "
                        "to look for it in ~/.iron/ml\n");
        return -1;
    }
    package_dir(root, sizeof(root), dir, p);
    int c = check_package(root, p, why, sizeof(why));
    if (c == PKG_OK) return fill(root, out);

    char size[32];
    size_text(size, sizeof(size), p->size);
    if (iron_downloads_offline()) {
        fprintf(stderr,
                "error: `import ml` needs the ml backend package (LibTorch %s %s, bridge ABI %d, %s), "
                "and %s; downloads are off (--offline or IRON_OFFLINE)\n",
                p->version, p->flavor, IRON_ML_ABI_VERSION, host, why);
        how_to_install(p);
        return -1;
    }
#ifdef _WIN32
    fprintf(stderr, "error: the ml module has no backend for Windows yet\n");
    return -1;
#else
    char extras[224];
    extras_text(extras, sizeof(extras), p);
    fprintf(stderr, "iron: `import ml` needs the ml backend package (LibTorch %s %s%s%s, bridge ABI %d); "
                    "%s, so it is installed now\n",
            p->version, p->flavor, size, extras, IRON_ML_ABI_VERSION,
            c == PKG_MISSING ? "it is not installed" : why);
    fprintf(stderr, "iron: ml backend %s (%s)\n", p->flavor, choice.reason);
    if (install(lib_dir, p, FROM_ANY, false) != 0) {
        fprintf(stderr, "error: `import ml` needs the ml backend package, and installing it failed\n");
        return -1;
    }
    c = check_package(root, p, why, sizeof(why));
    if (c != PKG_OK) {
        fprintf(stderr, "error: the installed ml backend package is not usable: %s\n", why);
        return -1;
    }
    return fill(root, out);
#endif
}

/* ── `ironc ml` ─────────────────────────────────────────────────────────── */

static void usage(void) {
    fprintf(stderr,
            "usage: iron ml status\n"
            "       iron ml install [cpu|cu132|auto] [--from-source] [--force]\n"
            "       iron ml remove [FLAVOR...]\n");
}

static int cmd_status(const char *lib_dir, const Pin *pins, int npins) {
    const char *source = NULL;
    const char *want = requested(&source);
    printf("ml backend for iron %s, %s, bridge ABI %d (operators %s)\n", IRON_VERSION_STRING,
           iron_toolchain_host(), IRON_ML_ABI_VERSION, IRON_ML_OPS_DIGEST);
    char dir[4096];
    if (ml_dir(dir, sizeof(dir)) != 0) {
        fprintf(stderr, "error: HOME is not set\n");
        return 1;
    }
    char selected[4400] = "";
    if (strchr(want, '/')) {
        printf("selected: the package in %s (%s)\n", want, source);
        snprintf(selected, sizeof(selected), "%s", want);
    } else {
        Choice c;
        if (choose(lib_dir, pins, npins, want, source, &c) != 0) return 1;
        char root[4400], why[4600];
        package_dir(root, sizeof(root), dir, c.pin);
        bool ok = check_package(root, c.pin, why, sizeof(why)) == PKG_OK;
        printf("selected: %s (%s), %s\n", c.pin->flavor, c.reason,
               ok ? "installed" : "not installed: the next build that imports ml installs it");
        if (ok) snprintf(selected, sizeof(selected), "%s", root);
    }
    Manifest sm;
    if (selected[0] && read_manifest(selected, &sm) && flavor_cuda_major(sm.flavor) > 0) {
        /* cuDNN of the selected package (#2811): on where its libraries
         * are installed (the bridge checks every one of them again when it
         * loads, #2810). A package made by hand may hold them without the
         * manifest saying so. */
        char graph[4700];
        snprintf(graph, sizeof(graph), "%s/libtorch/lib/libcudnn_graph.so.9", selected);
        if (sm.extra[EXTRA_CUDNN][0] && is_file(graph))
            printf("cudnn: %s, installed with the package (on)\n", sm.extra[EXTRA_CUDNN]);
        else if (is_file(graph))
            printf("cudnn: libcudnn_graph.so.9 is in the package (on)\n");
        else
            printf("cudnn: not %s, so cuDNN is off (reinstall with `iron ml install %s --force`)\n",
                   sm.extra[EXTRA_CUDNN][0] ? "in the package any more" : "installed with the package",
                   sm.flavor);
        /* NVRTC's builtins of the selected package (#2835): without them
         * every operator whose kernel LibTorch compiles on the device at
         * first use raises on a CUDA tensor. A package made by hand may
         * hold the library without the manifest saying so. */
        char builtins[64] = "";
        char libs[4600];
        snprintf(libs, sizeof(libs), "%s/libtorch/lib", selected);
        DIR *d = opendir(libs);
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL)
            if (strncmp(e->d_name, "libnvrtc-builtins.so", 20) == 0)
                snprintf(builtins, sizeof(builtins), "%s", e->d_name);
        if (d) closedir(d);
        if (sm.extra[EXTRA_NVRTC][0] && builtins[0])
            printf("nvrtc: builtins %s, installed with the package (operators compiled on the device "
                   "are available)\n", sm.extra[EXTRA_NVRTC]);
        else if (builtins[0])
            printf("nvrtc: %s is in the package (operators compiled on the device are available)\n",
                   builtins);
        else
            printf("nvrtc: builtins not %s, so the operators LibTorch compiles on the device "
                   "(prod, det, lgamma, the special functions) raise on CUDA (reinstall with "
                   "`iron ml install %s --force`)\n",
                   sm.extra[EXTRA_NVRTC][0] ? "in the package any more" : "installed with the package",
                   sm.flavor);
    }
    printf("packages for this compiler:\n");
    for (int i = 0; i < npins; i++) {
        char root[4400], why[4600], size[32];
        package_dir(root, sizeof(root), dir, &pins[i]);
        int c = check_package(root, &pins[i], why, sizeof(why));
        size_text(size, sizeof(size), pins[i].size);
        char extras[224];
        extras_text(extras, sizeof(extras), &pins[i]);
        if (c == PKG_OK) {
            Manifest m;
            read_manifest(root, &m);
            char with[224] = "";
            for (int k = 0; k < EXTRA_COUNT; k++) {
                size_t l = strlen(with);
                if (m.extra[k][0]) snprintf(with + l, sizeof(with) - l, ", %s %s", k_extras[k].name, m.extra[k]);
            }
            printf("  %-6s %s (LibTorch %s%s, %s)\n", pins[i].flavor, root, m.libtorch, with,
                   strncmp(m.installed, "prebuilt", 8) == 0 ? "prebuilt bridge"
                   : strncmp(m.installed, "source", 6) == 0 ? "bridge built from source"
                                                             : "bridge built by hand");
        } else if (c == PKG_MISSING) {
            printf("  %-6s not installed (LibTorch %s%s%s)\n", pins[i].flavor, pins[i].version, size, extras);
        } else {
            printf("  %-6s not usable: %s\n", pins[i].flavor, why);
        }
    }
#ifndef _WIN32
    /* Packages of other ABIs or LibTorch versions: `iron ml remove`. */
    DIR *d = opendir(dir);
    bool header = false;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "libtorch-", 9) != 0 || strstr(e->d_name, ".stale-")) continue;
            bool mine = false;
            for (int i = 0; i < npins; i++) {
                char name[256];
                package_name(name, sizeof(name), &pins[i]);
                mine |= strcmp(name, e->d_name) == 0;
            }
            if (mine) continue;
            if (!header) printf("other packages in %s (not used by this compiler):\n", dir);
            header = true;
            printf("  %s\n", e->d_name);
        }
        closedir(d);
    }
    char dl[4096];
    if (downloads_dir(dl, sizeof(dl)) == 0) printf("downloads: %s\n", dl);
#endif
    return 0;
}

int iron_ml_cmd(const char *lib_dir, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "status";
    const char *host = iron_toolchain_host();
    Pin pins[8];
    int npins = read_pins(lib_dir, host, pins, 8);
    if (npins == 0) {
        fprintf(stderr, "error: the ml module has no backend for %s yet (no LibTorch pin for this "
                        "host in %s/ml/libtorch.pin)\n", host, lib_dir);
        return 1;
    }
    if (strcmp(sub, "status") == 0) {
        if (argc > 2) { usage(); return 1; }
        return cmd_status(lib_dir, pins, npins);
    }
#ifdef _WIN32
    (void)argv;
    fprintf(stderr, "error: the ml module has no backend for Windows yet\n");
    return 1;
#else
    if (strcmp(sub, "install") == 0) {
        const char *flavor = NULL;
        bool from_source = false, force = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--from-source") == 0) from_source = true;
            else if (strcmp(argv[i], "--force") == 0) force = true;
            else if (argv[i][0] != '-' && !flavor) flavor = argv[i];
            else { usage(); return 1; }
        }
        const char *source = "iron ml install";
        if (!flavor) flavor = requested(&source);
        if (strchr(flavor, '/')) {
            fprintf(stderr, "error: %s names a package directory (%s); iron ml install installs into "
                            "~/.iron/ml\n", source, flavor);
            return 1;
        }
        Choice c;
        if (choose(lib_dir, pins, npins, flavor, source, &c) != 0) return 1;
        char dir[4096], root[4400], why[4600];
        if (ml_dir(dir, sizeof(dir)) != 0) {
            fprintf(stderr, "error: HOME is not set\n");
            return 1;
        }
        package_dir(root, sizeof(root), dir, c.pin);
        if (strcmp(flavor, "auto") == 0) fprintf(stderr, "iron: ml backend %s (%s)\n", c.pin->flavor, c.reason);
        if (!force && !from_source && check_package(root, c.pin, why, sizeof(why)) == PKG_OK) {
            fprintf(stderr, "iron: ml backend %s is already installed in %s\n", c.pin->flavor, root);
            return 0;
        }
        return install(lib_dir, c.pin, from_source ? FROM_SOURCE : FROM_ANY, force || from_source);
    }
    if (strcmp(sub, "remove") == 0) {
        char dir[4096], dl[4096];
        if (ml_dir(dir, sizeof(dir)) != 0 || downloads_dir(dl, sizeof(dl)) != 0) {
            fprintf(stderr, "error: HOME is not set\n");
            return 1;
        }
        for (int a = 2; a < argc; a++) {
            if (!pin_named(pins, npins, argv[a])) {
                fprintf(stderr, "error: '%s' is not a flavor pinned for %s\n", argv[a], host);
                return 1;
            }
        }
        int removed = 0;
        if (argc == 2) {
            /* Everything: every package in ~/.iron/ml and the archives
             * this compiler would download again. */
            DIR *d = opendir(dir);
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)) != NULL) {
                    if (strncmp(e->d_name, "libtorch-", 9) != 0 &&
                        strncmp(e->d_name, ".staging-", 9) != 0)
                        continue;
                    char path[4400];
                    snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
                    iron_toolchain_remove_tree(path);
                    printf("removed %s\n", path);
                    removed++;
                }
                closedir(d);
            }
        }
        for (int i = 0; i < npins; i++) {
            bool named = argc == 2;
            for (int a = 2; a < argc; a++) named |= strcmp(argv[a], pins[i].flavor) == 0;
            if (!named) continue;
            char root[4400], name[512], file[4700];
            package_dir(root, sizeof(root), dir, &pins[i]);
            if (argc > 2 && is_dir(root)) {
                iron_toolchain_remove_tree(root);
                printf("removed %s\n", root);
                removed++;
            }
            url_file_name(name, sizeof(name), pins[i].url);
            snprintf(file, sizeof(file), "%s/%s", dl, name);
            if (unlink(file) == 0) printf("removed %s\n", file);
            bridge_asset(name, sizeof(name), &pins[i]);
            snprintf(file, sizeof(file), "%s/%s", dl, name);
            if (unlink(file) == 0) printf("removed %s\n", file);
            for (int k = 0; k < EXTRA_COUNT; k++) {
                if (!pins[i].extra[k].version[0]) continue;
                url_file_name(name, sizeof(name), pins[i].extra[k].url);
                snprintf(file, sizeof(file), "%s/%s", dl, name);
                if (unlink(file) == 0) printf("removed %s\n", file);
            }
        }
        if (!removed) printf("no ml backend package to remove\n");
        return 0;
    }
    usage();
    return 1;
#endif
}
