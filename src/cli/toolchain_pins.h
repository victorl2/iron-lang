/* toolchain_pins.h: the one toolchain this compiler accepts.
 *
 * Bumping the toolchain is a change to this file: the LLVM release, the
 * bundle number (incremented when the bundle contents change for the same
 * LLVM) and the SHA-256 of each host archive, copied from the
 * SHA256SUMS the toolchain workflow publishes with the release
 * `toolchain-<llvm>-<bundle>`. An empty checksum means that host has no
 * bundle yet; ironc then refuses to download for it. */
#ifndef IRON_CLI_TOOLCHAIN_PINS_H
#define IRON_CLI_TOOLCHAIN_PINS_H

#define IRON_TOOLCHAIN_LLVM   "23.1.2"
#define IRON_TOOLCHAIN_BUNDLE "2"

/* Base URL of the release assets; the archive name is appended. */
#define IRON_TOOLCHAIN_URL \
    "https://github.com/victorl2/iron-lang/releases/download/toolchain-" \
    IRON_TOOLCHAIN_LLVM "-" IRON_TOOLCHAIN_BUNDLE "/"

typedef struct {
    const char *host;
    const char *sha256;   /* 64 lowercase hex digits */
} IronToolchainPin;

static const IronToolchainPin IRON_TOOLCHAIN_PINS[] = {
    { "macos-arm64",    "03da6b2e57da5fe0a1bd9180990879e456a7a84ec24c4a5812c8b7fee9fa1df0" },
    { "macos-x86_64",   "62877e6d77cfbe13ebe1b26ccc5bcf0deb13c773b9e6b6ab6a602f5e9ef269bc" },
    { "linux-x86_64",   "4718d4c0a460f65414849cfb6d07beedb634b66fb74ccb4f16a3e3a1ac98b840" },
    { "linux-arm64",    "023c0100f2c26d7f36d5b8ddbb3fc8fbf1c83a55812c950f1c62dc912b383ea8" },
    { "windows-x86_64", "2d88521b2203133148a58fb0cb3b4aff3b762e61ba6b30fbc45432cb924a8265" },
};

#endif /* IRON_CLI_TOOLCHAIN_PINS_H */
