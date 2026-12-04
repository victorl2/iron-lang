#include "cli/target.h"
#include "cli/toolchain.h"
#include <string.h>

static const IronCrossTarget k_targets[] = {
    { "linux-x86_64",   "x86_64-linux-musl",       IRON_OS_LINUX,   "x86_64",  true  },
    { "linux-arm64",    "aarch64-linux-musl",      IRON_OS_LINUX,   "aarch64", true  },
    { "macos-arm64",    "arm64-apple-macosx11.0",  IRON_OS_MACOS,   "aarch64", true  },
    { "macos-x86_64",   "x86_64-apple-macosx11.0", IRON_OS_MACOS,   "x86_64",  true  },
    { "windows-x86_64", "x86_64-pc-windows-msvc",  IRON_OS_WINDOWS, "x86_64",  true  },
};

const IronCrossTarget *iron_target_lookup(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(k_targets) / sizeof(k_targets[0]); i++)
        if (strcmp(k_targets[i].name, name) == 0) return &k_targets[i];
    return NULL;
}

const char *iron_target_names(void) {
    return "linux-x86_64, linux-arm64, macos-arm64, macos-x86_64, windows-x86_64";
}

bool iron_target_is_host(const char *name) {
    const char *host = iron_toolchain_host();
    return name && host && strcmp(name, host) == 0;
}

/* Only generate known backend flags. In particular, native must describe
 * the CPU on which Clang runs, so it is unavailable for cross builds. */
const char *iron_target_cpu_flag(const IronCrossTarget *target, const char *cpu, bool cross) {
    if (!target || !cpu) return NULL;
    bool x86 = strcmp(target->arch, "x86_64") == 0;
    if (!strcmp(cpu, "native")) return cross ? NULL : (x86 ? "-march=native" : "-mcpu=native");
    if (x86) {
        if (!strcmp(cpu, "x86-64")) return "-march=x86-64";
        if (!strcmp(cpu, "x86-64-v2")) return "-march=x86-64-v2";
        if (!strcmp(cpu, "x86-64-v3")) return "-march=x86-64-v3";
        if (!strcmp(cpu, "x86-64-v4")) return "-march=x86-64-v4";
    } else if (!strcmp(target->arch, "aarch64")) {
        if (!strcmp(cpu, "apple-m1")) return "-mcpu=apple-m1";
        if (!strcmp(cpu, "armv8-a")) return "-march=armv8-a";
        if (!strcmp(cpu, "armv8.2-a+crypto")) return "-march=armv8.2-a+crypto";
        if (!strcmp(cpu, "neoverse-n1")) return "-mcpu=neoverse-n1";
    }
    return NULL;
}
