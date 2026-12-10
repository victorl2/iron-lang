/* ml_backend.h: the native backend package a program that imports ml
 * links (issue #1100).
 *
 * `iron check` and the editor need only stdlib/ml.iron. Building a program
 * that imports ml compiles stdlib/iron_ml.c and links the bridge library of
 * a backend package: LibTorch plus the bridge built against it by
 * lib/ml/build_backend.sh. ironc looks for the package at
 *
 *   1. $IRON_ML_BACKEND, a package directory (it contains a '/'), or a
 *      flavor pinned for the host ("cpu", "cu132") in its default place
 *   2. ~/.iron/ml/libtorch-<version>-<flavor>-abi<N>, for the first flavor
 *      pinned for the host that is installed (cpu before CUDA)
 *
 * where <version> and <flavor> come from the host's lines of
 * lib/ml/libtorch.pin and <N> is the bridge ABI of iron_ml_abi.h. The package's manifest.txt must name
 * that ABI and this host; the LibTorch version must match the pin (only a
 * warning for $IRON_ML_BACKEND). A missing or mismatched package is an
 * error that names the package wanted and how to build it. */
#ifndef IRON_CLI_ML_BACKEND_H
#define IRON_CLI_ML_BACKEND_H

typedef struct {
    char root[4096];       /* package directory */
    char bridge[4096];     /* absolute path of the bridge library */
    char lib_dir[4096];    /* its directory, the executable's rpath */
    char libtorch[64];     /* LibTorch version from the manifest */
} IronMlBackend;

/* Locate and check the package. lib_dir is ironc's lib (or src) base
 * directory, which holds ml/libtorch.pin and ml/build_backend.sh.
 * Returns 0, or -1 after printing why there is no usable package. */
int iron_ml_backend_find(const char *lib_dir, IronMlBackend *out);

#endif /* IRON_CLI_ML_BACKEND_H */
