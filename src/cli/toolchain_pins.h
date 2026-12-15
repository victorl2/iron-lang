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

/* The Windows SDK and CRT the Windows runtime is compiled against on a
 * Linux host (scripts/toolchain/install_winsdk.sh, #1797): the xwin
 * release that fetches them and the SHA-256 of its Linux x86_64 archive,
 * the Visual Studio channel manifest it reads (Microsoft serves it under
 * a path that names its content) and that file's SHA-256, the SDK and CRT
 * versions taken from it, and the digest of the resulting directory
 * (scripts/rt/winsdk.py digest). Bumping any of them is a change to this
 * file, followed by a rebuild of the CI runner image. The SDK and CRT are
 * Microsoft's: they stay on the machine that downloaded them and are
 * never committed, attached to a release or put in a bundle. */
#define IRON_WINSDK_XWIN            "0.10.0"
#define IRON_WINSDK_XWIN_SHA256     "d870eb4b2f390878af6da1ccd3cf321d22fcb72720984853b4be732ae597fc88"
#define IRON_WINSDK_MANIFEST_URL \
    "https://download.visualstudio.microsoft.com/download/pr/818333a1-5ddd-4c7f-90ab-8c5c9d9fe944/ed3b9b0dbf7910ab676d62db93031fe6709954463e9da2d13c1bd62f36328991/VisualStudio.17.Release.chman"
#define IRON_WINSDK_MANIFEST_SHA256 "14ccdd4929aa08b2a381f35cb19b2fd65242db2fa2a7dd387c595b817a7ed99b"
#define IRON_WINSDK_SDK             "10.0.26100"
#define IRON_WINSDK_CRT             "14.44.17.14"
#define IRON_WINSDK_TREE_SHA256     "f34d330a82da3afcd4f7597084db0a525a39ac3414ee5c03f40f3e8901316890"

#endif /* IRON_CLI_TOOLCHAIN_PINS_H */
