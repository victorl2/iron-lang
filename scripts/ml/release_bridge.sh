#!/bin/bash
# release_bridge.sh - build the ml bridge a release publishes (#1168).
#
# Builds the bridge for one flavor of this host's lines in
# src/ml/libtorch.pin with src/ml/build_backend.sh, against the LibTorch
# archive given (already downloaded and checked), and packs the bridge
# without LibTorch, which users download from the pinned URL:
#
#   <out>/iron-ml-bridge-<version>-<host>-<flavor>-abi<N>.tar.gz
#   <out>/iron-ml-bridge-<version>-<host>-<flavor>-abi<N>.tar.gz.sha256
#
# The archive holds one directory of that name with manifest.txt and
# lib/libiron_ml_bridge.{so,dylib}; ironc unpacks it over the LibTorch
# archive (src/cli/ml_backend.c). <version> is the compiler's
# (IRON_VERSION_FULL of CMakeLists.txt).
#
# A CUDA flavor needs the CUDA toolkit at configure time. Without nvcc on
# a dnf system (the manylinux_2_28 image the Linux bridges are built in,
# for glibc 2.28) the toolkit components it needs are installed from
# NVIDIA's repository.
#
# usage: scripts/ml/release_bridge.sh <flavor> <libtorch-archive> <out-dir>
set -euo pipefail

if [ $# -ne 3 ]; then
    sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
flavor=$1 archive=$2 out=$3
root=$(cd "$(dirname "$0")/../.." && pwd)

case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) host=linux-x86_64 ;;
    Darwin-arm64) host=macos-arm64 ;;
    *) echo "release_bridge.sh: no ml bridge for $(uname -s) $(uname -m)" >&2; exit 1 ;;
esac
version=$(sed -n 's/^set(IRON_VERSION_FULL "\(.*\)")/\1/p' "$root/CMakeLists.txt")
abi=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9][0-9]*\).*/\1/p' "$root/src/stdlib/iron_ml_abi.h")
[ -n "$version" ] && [ -n "$abi" ] || { echo "release_bridge.sh: cannot read the version or the ABI" >&2; exit 1; }

if [ "$flavor" != cpu ] && ! command -v nvcc >/dev/null 2>&1; then
    # cu132 -> CUDA 13.2, packages named 13-2.
    digits=${flavor#cu}
    cuda="${digits%?}-${digits#"${digits%?}"}"
    if [ -x /usr/local/cuda-${cuda/-/.}/bin/nvcc ]; then
        :
    elif command -v dnf >/dev/null 2>&1; then
        dnf -y -q install dnf-plugins-core >/dev/null
        dnf config-manager --add-repo "https://developer.download.nvidia.com/compute/cuda/repos/rhel8/$(uname -m)/cuda-rhel8.repo"
        # What LibTorch's CMake configuration (Caffe2/public/cuda.cmake)
        # looks for, and nothing else of the toolkit.
        dnf -y -q install "cuda-nvcc-$cuda" "cuda-cudart-devel-$cuda" "cuda-driver-devel-$cuda" \
            "cuda-nvrtc-devel-$cuda" "cuda-nvtx-$cuda" "cuda-cupti-$cuda" "libcublas-devel-$cuda" \
            "libcufft-devel-$cuda" "libcurand-devel-$cuda" "libcusparse-devel-$cuda" \
            "libcusolver-devel-$cuda" "libnvjitlink-devel-$cuda" "libcufile-devel-$cuda"
    else
        echo "release_bridge.sh: the $flavor bridge needs the CUDA toolkit (nvcc)" >&2
        exit 1
    fi
    export PATH="/usr/local/cuda-${cuda/-/.}/bin:$PATH"
    export CUDA_HOME="/usr/local/cuda-${cuda/-/.}"
fi

# LibTorch's macOS libraries need macOS 14; the bridge asks for no more.
[ "$host" = macos-arm64 ] && export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-14.0}

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
sh "$root/src/ml/build_backend.sh" --flavor "$flavor" --archive "$archive" --prefix "$work/pkg" \
    --jobs "${JOBS:-4}"

name="iron-ml-bridge-$version-$host-$flavor-abi$abi"
mkdir -p "$work/$name" "$out"
cp "$work/pkg/manifest.txt" "$work/$name/"
cp -R "$work/pkg/lib" "$work/$name/lib"
case "$host" in
    linux-*) strip --strip-unneeded "$work/$name"/lib/*.so ;;
    macos-*) strip -x "$work/$name"/lib/*.dylib ;;
esac
tar -czf "$out/$name.tar.gz" -C "$work" "$name"
if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$out/$name.tar.gz" | awk '{print $1}' > "$out/$name.tar.gz.sha256"
else
    shasum -a 256 "$out/$name.tar.gz" | awk '{print $1}' > "$out/$name.tar.gz.sha256"
fi
cat "$work/$name/manifest.txt"
ls -l "$out/$name.tar.gz"
echo "sha256 $(cat "$out/$name.tar.gz.sha256")"
