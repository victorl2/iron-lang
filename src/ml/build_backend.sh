#!/bin/sh
# build_backend.sh -- build the ml backend package from source (issues
# #1100, #1168). Users never run this: ironc runs it for
# `iron ml install --from-source`, and when no prebuilt bridge fits the
# compiler (a development build); the release workflow runs it to build
# the bridges it publishes.
#
# Downloads the pinned LibTorch distribution for this host (libtorch.pin,
# checksum verified) unless --archive gives it, builds the bridge
# (bridge/) against it with upstream's CMake package, and installs a
# self-contained package:
#
#   <prefix>/manifest.txt              bridge ABI, operator digest, digest of
#                                      the bridge's sources, LibTorch version,
#                                      host, triple, C++ ABI, library paths
#   <prefix>/lib/libiron_ml_bridge.*   the bridge (finds LibTorch relative
#                                      to itself)
#   <prefix>/libtorch/                 the LibTorch distribution
#
# The default prefix is ~/.iron/ml/<package>. Python is not needed.
# For a CUDA flavor ironc then adds NVRTC's builtins from NVIDIA's wheel
# (the nvrtc line of libtorch.pin, #2835) and records them in the
# manifest; a package this script alone made lacks them, and the compiler
# reinstalls it.
#
# Usage: build_backend.sh [--flavor cpu|cu132] [--prefix DIR] [--archive ZIP]
#                         [--cache DIR] [--jobs N] [--print-prefix]
#        build_backend.sh --bridge-digest
# The flavor is cpu (the default) or a CUDA flavor listed for the host in
# libtorch.pin; a CUDA flavor also needs the CUDA toolkit (nvcc), which
# upstream's CMake package looks for at configure time.
# --bridge-digest prints the digest of what the bridge is made of (bridge/,
# iron_ml_abi.h and iron_ml_ops_abi.h) and builds nothing. The manifest names
# it as bridge-sources, and scripts/ml/bridge_sources.sh compares it (#4019).
# Needs: cmake 3.18+, a C++20 compiler (CXX, else c++), curl unless
# --archive is given, sha256sum or shasum.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
stdlib="$here/../stdlib"
prefix=""
flavor=cpu
archive=""
cache="${XDG_CACHE_HOME:-${HOME:-/tmp}/.cache}/iron-ml"
jobs=4
print_prefix=0
print_digest=0

while [ $# -gt 0 ]; do
    case "$1" in
        --flavor) flavor="$2"; shift 2 ;;
        --prefix) prefix="$2"; shift 2 ;;
        --archive) archive="$2"; shift 2 ;;
        --cache) cache="$2"; shift 2 ;;
        --jobs) jobs="$2"; shift 2 ;;
        --print-prefix) print_prefix=1; shift ;;
        --bridge-digest) print_digest=1; shift ;;
        -h|--help) sed -n '2,36p' "$0"; exit 0 ;;
        *) echo "build_backend.sh: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
    else shasum -a 256 "$1" | awk '{print $1}'; fi
}

# Of the name and the contents of each file, in one order everywhere.
bridge_digest() {
    list=$(mktemp "${TMPDIR:-/tmp}/iron-ml-digest-XXXXXX")
    for f in $(ls "$here/bridge" | grep -E '\.(cpp|h|txt)$' | LC_ALL=C sort); do
        echo "$f $(sha256_of "$here/bridge/$f")"
    done >"$list"
    for f in iron_ml_abi.h iron_ml_ops_abi.h; do
        echo "$f $(sha256_of "$stdlib/$f")"
    done >>"$list"
    sha256_of "$list" | cut -c1-16
    rm -f "$list"
}
if [ "$print_digest" = 1 ]; then
    bridge_digest
    exit 0
fi

case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) host=linux-x86_64; triple=x86_64-unknown-linux-gnu ;;
    Darwin-arm64) host=macos-arm64; triple=arm64-apple-darwin ;;
    *) echo "build_backend.sh: no LibTorch CPU pin for $(uname -s) $(uname -m); the first targets are linux-x86_64 and macos-arm64" >&2
       exit 1 ;;
esac

missing=""
command -v cmake >/dev/null 2>&1 || missing="CMake 3.18 or later"
if [ -n "${CXX:-}" ]; then command -v "$CXX" >/dev/null 2>&1 || missing="${missing:+$missing and }the C++ compiler CXX=$CXX"
else command -v c++ >/dev/null 2>&1 || missing="${missing:+$missing and }a C++20 compiler (c++)"; fi
if [ -n "$missing" ]; then
    echo "build_backend.sh: building the ml bridge from source needs $missing" >&2
    exit 1
fi

abi=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9][0-9]*\).*/\1/p' "$stdlib/iron_ml_abi.h")
pin=$(grep "^$host $flavor " "$here/libtorch.pin" || true)
if [ -z "$abi" ] || [ -z "$pin" ]; then
    echo "build_backend.sh: cannot read the ABI version, or libtorch.pin has no $flavor build for $host" >&2
    exit 1
fi
version=$(echo "$pin" | awk '{print $3}')
url=$(echo "$pin" | awk '{print $4}')
sha=$(echo "$pin" | awk '{print $5}')
package="libtorch-$version-$flavor-abi$abi"

if [ -z "$prefix" ]; then
    prefix="${HOME:?HOME is not set}/.iron/ml/$package"
fi
if [ "$print_prefix" = 1 ]; then
    echo "$prefix"
    exit 0
fi

if [ -z "$archive" ]; then
    mkdir -p "$cache"
    archive="$cache/$(basename "$url" | sed 's/%2B/+/g')"
    if [ ! -f "$archive" ] || [ "$(sha256_of "$archive")" != "$sha" ]; then
        echo "Downloading LibTorch $version $flavor ($host) ..."
        curl -fL --retry 3 -o "$archive.part" "$url"
        mv "$archive.part" "$archive"
    fi
fi
got=$(sha256_of "$archive")
if [ "$got" != "$sha" ]; then
    echo "build_backend.sh: $archive has SHA-256 $got, the pin is $sha" >&2
    exit 1
fi

stage="$prefix.stage.$$"
rm -rf "$stage"
mkdir -p "$stage"
trap 'rm -rf "$stage"' EXIT
echo "Unpacking LibTorch $version ..."
(cd "$stage" && cmake -E tar xf "$archive")
if [ ! -f "$stage/libtorch/share/cmake/Torch/TorchConfig.cmake" ]; then
    echo "build_backend.sh: $archive is not a LibTorch distribution" >&2
    exit 1
fi

echo "Building the bridge (ABI $abi) ..."
cmake -S "$here/bridge" -B "$stage/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$stage/libtorch" \
    -DCMAKE_INSTALL_PREFIX="$stage" \
    -DIRON_ML_STDLIB_DIR="$stdlib" \
    -DIRON_ML_BRIDGE_SOURCES="$(bridge_digest)" \
    -DIRON_ML_HOST="$host" \
    -DIRON_ML_TRIPLE="$triple" \
    -DIRON_ML_FLAVOR="$flavor" >"$stage/configure.log" 2>&1 || {
        cat "$stage/configure.log" >&2
        exit 1
    }
cmake --build "$stage/build" --parallel "$jobs"
cmake --install "$stage/build" >/dev/null
rm -rf "$stage/build" "$stage/configure.log"

rm -rf "$prefix"
mkdir -p "$(dirname "$prefix")"
mv "$stage" "$prefix"
trap - EXIT
echo "Installed the ml backend in $prefix"
cat "$prefix/manifest.txt"
