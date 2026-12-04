#!/bin/bash
# linux_bundle.sh - build a Linux toolchain bundle the way the toolchain
# workflow does, on any machine with podman or docker.
#
# The Linux bundles are built inside the image pinned in
# scripts/toolchain/linux-images (an old glibc with a current compiler), so
# that they run on every distribution with that glibc or a newer one. This
# runs build_llvm.sh, pack.sh and check_glibc.sh in that image.
#
# usage: scripts/toolchain/linux_bundle.sh <llvm-version> <bundle> <host> <out-dir> [jobs]
#   host is linux-x86_64 or linux-arm64 and must be this machine's architecture
#
# Leaves <out-dir>/bundle/iron-toolchain-<llvm>-<bundle>-<host>.tar.gz, its
# .sha256 and the unpacked bundle; <out-dir> also keeps the LLVM checkout
# and build tree, so a second run only rebuilds what changed.
#
# Environment:
#   CONTAINER_ENGINE  podman or docker (default: podman when installed)
#   CONTAINER_ARGS    extra arguments for `run`, e.g. "--memory=32g"
#   GLIBC_MAX         the glibc the bundle may need at most (default 2.28)
set -euo pipefail

if [ $# -lt 4 ]; then
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
llvm=$1 bundle=$2 host=$3 out=$4 jobs=${5:-}
here=$(cd "$(dirname "$0")" && pwd)
image=$(sed -n "s/^$host //p" "$here/linux-images")
[ -n "$image" ] || { echo "linux_bundle.sh: no image for $host in $here/linux-images" >&2; exit 1; }
engine=${CONTAINER_ENGINE:-}
if [ -z "$engine" ]; then
    if command -v podman >/dev/null 2>&1; then engine=podman; else engine=docker; fi
fi
mkdir -p "$out"
out=$(cd "$out" && pwd)

# The script below is run by the shell in the container, with its own "$@".
# shellcheck disable=SC2086,SC2016
"$engine" run --rm ${CONTAINER_ARGS:-} \
    -v "$here":/scripts:ro,z -v "$out":/out:z \
    -e LLVM_LINK_JOBS="${LLVM_LINK_JOBS:-2}" \
    "$image" bash -euo pipefail -c '
        command -v ninja >/dev/null || pipx install ninja >/dev/null
        /scripts/build_llvm.sh "$1" "$3" /out $5
        /scripts/pack.sh /out/prefix "$1" "$2" "$3" /out/bundle
        /scripts/check_glibc.sh "/out/bundle/iron-toolchain-$1-$2-$3" "$4"
    ' linux_bundle "$llvm" "$bundle" "$host" "${GLIBC_MAX:-2.28}" "$jobs"
