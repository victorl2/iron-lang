#!/bin/bash
# install_windows_builtins.sh - take the Windows compiler builtins out of the
# pinned Windows toolchain bundle, for building the Windows runtime on Linux
# (scripts/rt/build_windows_bundle.sh with IRON_WINDOWS_BUILTINS set, #1797).
#
# Every Windows program links clang_rt.builtins.lib from the runtime bundle.
# The Linux toolchain bundle carries the builtins for Linux only; the
# Windows one is this project's own release asset, pinned by checksum in
# src/cli/toolchain_pins.h, and the library is LLVM's.
#
# usage: scripts/toolchain/install_windows_builtins.sh <dest-dir>
#   Writes <dest-dir>/toolchain.txt and
#   <dest-dir>/lib/clang/<n>/lib/windows/clang_rt.builtins-x86_64.lib.
#   IRON_TOOLCHAIN_URL overrides the download base URL.
set -euo pipefail
if [ $# -ne 1 ]; then
    sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
pins=$root/src/cli/toolchain_pins.h
llvm=$(sed -n 's/^#define IRON_TOOLCHAIN_LLVM *"\(.*\)".*/\1/p' "$pins")
bundle=$(sed -n 's/^#define IRON_TOOLCHAIN_BUNDLE *"\(.*\)".*/\1/p' "$pins")
sha=$(sed -n 's/.*{ *"windows-x86_64", *"\([0-9a-f]*\)" *}.*/\1/p' "$pins")
[ -n "$sha" ] || { echo "install_windows_builtins.sh: no Windows bundle is pinned in $pins" >&2; exit 1; }
mkdir -p "$1"
dest=$(cd "$1" && pwd)
if [ -f "$dest/toolchain.txt" ] && grep -q "^llvm $llvm\$" "$dest/toolchain.txt" && grep -q "^bundle $bundle\$" "$dest/toolchain.txt" \
   && ls "$dest"/lib/clang/*/lib/windows/clang_rt.builtins-x86_64.lib >/dev/null 2>&1; then
    echo "Windows builtins of llvm $llvm bundle $bundle already at $dest"
    exit 0
fi
name="iron-toolchain-$llvm-$bundle-windows-x86_64.tar.gz"
base=${IRON_TOOLCHAIN_URL:-https://github.com/victorl2/iron-lang/releases/download/toolchain-$llvm-$bundle/}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo "downloading $base$name"
curl -fL --retry 3 -sS -o "$work/$name" "$base$name"
got=$(sha256sum "$work/$name" | cut -d' ' -f1)
if [ "$got" != "$sha" ]; then
    echo "install_windows_builtins.sh: checksum mismatch for $name: expected $sha, got $got" >&2
    exit 1
fi
mkdir "$work/out"
tar --no-same-owner -xzf "$work/$name" -C "$work/out" --strip-components=1 --wildcards \
    '*/toolchain.txt' '*/lib/clang/*/lib/windows/clang_rt.builtins-x86_64.lib'
ls "$work"/out/lib/clang/*/lib/windows/clang_rt.builtins-x86_64.lib >/dev/null
grep -q "^llvm $llvm\$" "$work/out/toolchain.txt" && grep -q "^bundle $bundle\$" "$work/out/toolchain.txt" \
    || { echo "install_windows_builtins.sh: $name is not llvm $llvm bundle $bundle" >&2; exit 1; }
rm -rf "$dest/lib" "$dest/toolchain.txt"
# The manifest last: a directory with one is complete.
mv "$work/out/lib" "$dest/lib"
mv "$work/out/toolchain.txt" "$dest/toolchain.txt"
echo "Windows builtins of llvm $llvm bundle $bundle installed at $dest"
