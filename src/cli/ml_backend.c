/* ml_backend.c: find and check the ml backend package (ml_backend.h). */
#include "cli/ml_backend.h"

#include "cli/toolchain.h"
#include "util/os.h"  /* S_ISREG on Windows */
#include "stdlib/iron_ml_abi.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = '\0';
}

/* The flavors pinned for this host, in the order of libtorch.pin. */
typedef struct {
    char flavor[32];
    char version[64];
} Pin;

static int read_pins(const char *lib_dir, const char *host, Pin *pins, int cap) {
    char path[4200];
    snprintf(path, sizeof(path), "%s/ml/libtorch.pin", lib_dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int n = 0;
    char line[1024];
    while (n < cap && fgets(line, sizeof(line), f)) {
        char h[64], fl[32], v[64];
        if (line[0] == '#' || sscanf(line, "%63s %31s %63s", h, fl, v) != 3) continue;
        if (strcmp(h, host) != 0) continue;
        snprintf(pins[n].flavor, sizeof(pins[n].flavor), "%s", fl);
        snprintf(pins[n].version, sizeof(pins[n].version), "%s", v);
        n++;
    }
    fclose(f);
    return n;
}

static void package_dir(char *out, size_t cap, const char *home, const Pin *p) {
    snprintf(out, cap, "%s/.iron/ml/libtorch-%s-%s-abi%d", home, p->version, p->flavor,
             IRON_ML_ABI_VERSION);
}

typedef struct {
    bool header;
    int abi;
    char libtorch[64];
    char host[64];
    char flavor[32];
    char bridge[1024];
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
        else if (strcmp(key, "libtorch") == 0) snprintf(m->libtorch, sizeof(m->libtorch), "%s", val);
        else if (strcmp(key, "host") == 0) snprintf(m->host, sizeof(m->host), "%s", val);
        else if (strcmp(key, "flavor") == 0) snprintf(m->flavor, sizeof(m->flavor), "%s", val);
        else if (strcmp(key, "bridge") == 0) snprintf(m->bridge, sizeof(m->bridge), "%s", val);
    }
    fclose(f);
    return true;
}

static void how_to_build(const char *lib_dir, const char *version) {
    fprintf(stderr,
            "  build it with: sh %s/ml/build_backend.sh\n"
            "    (downloads LibTorch %s CPU for this host, about 130 MB, and needs cmake 3.18+\n"
            "    and a C++20 compiler; no Python; --flavor cu132 builds the CUDA package), or\n"
            "    set IRON_ML_BACKEND to a package directory or to the flavor to use.\n"
            "  `iron check` and the editor work without the backend.\n",
            lib_dir, version);
}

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
    const char *version = pins[0].version;

    /* IRON_ML_BACKEND: a package directory, or a flavor of libtorch.pin
     * ("cpu", "cu132") in its default place. */
    const char *env = getenv("IRON_ML_BACKEND");
    bool from_env = env && *env && strchr(env, '/');
    const Pin *wanted = NULL;
    if (env && *env && !from_env) {
        for (int i = 0; i < npins && !wanted; i++)
            if (strcmp(pins[i].flavor, env) == 0) wanted = &pins[i];
        if (!wanted) {
            fprintf(stderr, "error: IRON_ML_BACKEND='%s' is neither a directory nor a flavor pinned "
                            "for %s in %s/ml/libtorch.pin\n", env, host, lib_dir);
            return -1;
        }
        version = wanted->version;
    }
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !*home) home = getenv("USERPROFILE");
#endif
    if (from_env) {
        snprintf(out->root, sizeof(out->root), "%s", env);
    } else if (!home || !*home) {
        fprintf(stderr, "error: `import ml` needs the ml backend package, and HOME is not set "
                        "to look for it in ~/.iron/ml\n");
        how_to_build(lib_dir, version);
        return -1;
    } else if (wanted) {
        package_dir(out->root, sizeof(out->root), home, wanted);
    } else {
        /* The first pinned flavor that is installed, else the first. */
        package_dir(out->root, sizeof(out->root), home, &pins[0]);
        for (int i = 0; i < npins; i++) {
            char dir[4096], man[4200];
            package_dir(dir, sizeof(dir), home, &pins[i]);
            snprintf(man, sizeof(man), "%s/manifest.txt", dir);
            if (is_file(man)) {
                snprintf(out->root, sizeof(out->root), "%s", dir);
                version = pins[i].version;
                break;
            }
        }
    }

    Manifest m;
    if (!read_manifest(out->root, &m)) {
        fprintf(stderr,
                "error: `import ml` needs the ml backend package (LibTorch %s, bridge ABI %d, %s), "
                "and there is none in %s%s\n",
                version, IRON_ML_ABI_VERSION, host, out->root,
                from_env ? " (IRON_ML_BACKEND)" : "");
        how_to_build(lib_dir, version);
        return -1;
    }
    if (!m.header || m.abi != IRON_ML_ABI_VERSION || strcmp(m.host, host) != 0 || !m.bridge[0]) {
        fprintf(stderr,
                "error: the ml backend package in %s is for bridge ABI %d, LibTorch %s, %s; "
                "this compiler needs bridge ABI %d, LibTorch %s, %s\n",
                out->root, m.abi, m.libtorch[0] ? m.libtorch : "?", m.host[0] ? m.host : "?",
                IRON_ML_ABI_VERSION, version, host);
        how_to_build(lib_dir, version);
        return -1;
    }
    size_t vl = strlen(version);
    bool same_torch = strncmp(m.libtorch, version, vl) == 0 &&
                      (m.libtorch[vl] == '\0' || m.libtorch[vl] == '+');
    if (!same_torch) {
        if (!from_env) {
            fprintf(stderr,
                    "error: the ml backend package in %s is built against LibTorch %s; this compiler "
                    "pins LibTorch %s\n", out->root, m.libtorch, version);
            how_to_build(lib_dir, version);
            return -1;
        }
        fprintf(stderr,
                "warning: IRON_ML_BACKEND='%s' is built against LibTorch %s; this compiler pins "
                "LibTorch %s\n", out->root, m.libtorch, version);
    }
    snprintf(out->libtorch, sizeof(out->libtorch), "%s", m.libtorch);
    int n = snprintf(out->bridge, sizeof(out->bridge), "%s/%s", out->root, m.bridge);
    if (n < 0 || (size_t)n >= sizeof(out->bridge) || !is_file(out->bridge)) {
        fprintf(stderr, "error: the ml backend package in %s has no bridge library %s\n",
                out->root, m.bridge);
        how_to_build(lib_dir, version);
        return -1;
    }
    snprintf(out->lib_dir, sizeof(out->lib_dir), "%s", out->bridge);
    char *slash = strrchr(out->lib_dir, '/');
    if (slash) *slash = '\0';
    return 0;
}
