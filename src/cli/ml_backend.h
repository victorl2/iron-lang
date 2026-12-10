/* ml_backend.h: the native backend package a program that imports ml
 * links (issues #1100, #1168).
 *
 * `iron check` and the editor need only stdlib/ml.iron. Building a program
 * that imports ml compiles stdlib/iron_ml.c and links the bridge library of
 * a backend package: LibTorch plus the bridge built against it. A package
 * lives in
 *
 *   ~/.iron/ml/libtorch-<version>-<flavor>-abi<N>
 *
 * where <version> and <flavor> come from the host's lines of
 * lib/ml/libtorch.pin and <N> is the bridge ABI of iron_ml_abi.h. The
 * flavor is chosen by --ml-backend, else IRON_ML_BACKEND, else `[ml]
 * backend` of iron.toml (which `iron` passes on as IRON_ML_BACKEND), else
 * "auto": a CUDA flavor when an NVIDIA driver new enough for it is
 * present (libcuda, no toolkit needed), otherwise cpu. A value containing
 * '/' names a package directory, which is used as it is.
 *
 * The package's manifest.txt must name the bridge ABI, operator digest,
 * host, flavor and LibTorch version of this compiler. When it is missing
 * or does not match, the package is installed on the spot:
 *
 *   1. the bridge, iron-ml-bridge-<iron version>-<host>-<flavor>-abi<N>.tar.gz
 *      from the release of this compiler's version ($IRON_ML_URL overrides
 *      the base URL), checked against its .sha256;
 *   2. the LibTorch archive from the URL in libtorch.pin, checked against
 *      the pinned SHA-256 (LibTorch is PyTorch's to distribute and is
 *      never re-hosted);
 *
 * both kept in the download cache ($IRON_CACHE_DIR/downloads, else
 * ~/.iron/cache/downloads), where a partial download is resumed. They are
 * unpacked into a staging directory that is renamed into place, under a
 * lock per package, so parallel builds install once. A compiler with no
 * published bridge (a development build), or whose operators differ from
 * the published one, builds the bridge from source with lib/ml/
 * build_backend.sh instead, which needs CMake and a C++20 compiler.
 * Under --offline or IRON_OFFLINE=1 nothing is downloaded: a missing
 * package is an error naming `iron ml install`. */
#ifndef IRON_CLI_ML_BACKEND_H
#define IRON_CLI_ML_BACKEND_H

typedef struct {
    char root[4096];       /* package directory */
    char bridge[4096];     /* absolute path of the bridge library */
    char lib_dir[4096];    /* its directory, the executable's rpath */
    char libtorch[64];     /* LibTorch version from the manifest */
} IronMlBackend;

/* --ml-backend: overrides IRON_ML_BACKEND for this process. */
void iron_ml_backend_set_choice(const char *choice);

/* Locate and check the package, installing it when it is missing or
 * stale. lib_dir is ironc's lib (or src) base directory, which holds
 * ml/libtorch.pin and ml/build_backend.sh. Returns 0, or -1 after
 * printing why there is no usable package. */
int iron_ml_backend_find(const char *lib_dir, IronMlBackend *out);

/* `ironc ml <status|install|remove>`. argv[0] is "ml". */
int iron_ml_cmd(const char *lib_dir, int argc, char **argv);

#endif /* IRON_CLI_ML_BACKEND_H */
