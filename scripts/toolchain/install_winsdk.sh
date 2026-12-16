#!/bin/bash
# install_winsdk.sh - fetch the pinned Windows SDK and CRT headers and import
# libraries, so the Windows runtime can be compiled on Linux
# (scripts/rt/build_windows_bundle.sh with IRON_WINSDK set, #1797).
#
# The files are Microsoft's and come under Microsoft's licence terms, linked
# from https://github.com/Jake-Shadle/xwin. Running this script with
# --accept-license accepts them for the machine it runs on. The project
# owner accepted them for this project's CI runner image (#1797); anyone
# else running the script accepts them for themselves. The result is used
# in place and never redistributed: it is not committed, not attached to a
# release and not put in a toolchain or runtime bundle
# (scripts/rt/winsdk.py check enforces the last).
#
# usage: scripts/toolchain/install_winsdk.sh --accept-license <dest-dir>
#   Everything fetched is pinned in src/cli/toolchain_pins.h: the xwin
#   release and its checksum, the Visual Studio channel manifest and its
#   checksum, the SDK and CRT versions, and the digest of the directory
#   that results. A difference anywhere is an error, so the Windows runtime
#   is compiled from the same headers every time.
#   Writes <dest-dir>/iron-winsdk.txt, which names what was installed.
#   Linux x86_64 only. Needs curl, tar, sha256sum and python3.
set -euo pipefail
if [ $# -ne 2 ] || [ "$1" != "--accept-license" ]; then
    sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
pins=$root/src/cli/toolchain_pins.h
pin() {
    local value
    # A value is on the #define's line or, for a long one, on the next.
    value=$(sed -n "/^#define IRON_WINSDK_$1[ \\\\]*\(\"\|\$\)/{s/^[^\"]*//;/^\$/{n;s/^[^\"]*//;};s/^\"\(.*\)\".*/\1/p;}" "$pins")
    [ -n "$value" ] || { echo "install_winsdk.sh: no IRON_WINSDK_$1 in $pins" >&2; exit 1; }
    printf '%s\n' "$value"
}
xwin_version=$(pin XWIN) xwin_sha=$(pin XWIN_SHA256)
manifest_url=$(pin MANIFEST_URL) manifest_sha=$(pin MANIFEST_SHA256)
sdk=$(pin SDK) crt=$(pin CRT) tree=$(pin TREE_SHA256)
stamp="xwin $xwin_version
manifest $manifest_sha
sdk $sdk
crt $crt
tree $tree"

[ "$(uname -s):$(uname -m)" = Linux:x86_64 ] || { echo "install_winsdk.sh: Linux x86_64 only" >&2; exit 1; }
mkdir -p "$2"
dest=$(cd "$2" && pwd)
if [ -f "$dest/iron-winsdk.txt" ] && [ "$(cat "$dest/iron-winsdk.txt")" = "$stamp" ]; then
    echo "Windows SDK $sdk and CRT $crt already at $dest"
    exit 0
fi
if [ -n "$(ls -A "$dest")" ]; then
    echo "install_winsdk.sh: $dest is not empty and does not hold the pinned SDK; remove it first" >&2
    exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
verify() {  # file, expected sha256, what
    local got
    got=$(sha256sum "$1" | cut -d' ' -f1)
    [ "$got" = "$2" ] || { echo "install_winsdk.sh: checksum mismatch for $3: expected $2, got $got" >&2; exit 1; }
}
name="xwin-$xwin_version-x86_64-unknown-linux-musl"
echo "downloading xwin $xwin_version"
curl -fsSL --retry 3 -o "$work/xwin.tar.gz" "https://github.com/Jake-Shadle/xwin/releases/download/$xwin_version/$name.tar.gz"
verify "$work/xwin.tar.gz" "$xwin_sha" "xwin $xwin_version"
mkdir "$work/xwin"
tar --no-same-owner -xzf "$work/xwin.tar.gz" -C "$work/xwin" --strip-components=1 "$name/xwin"
curl -fsSL --retry 3 -o "$work/channel.json" "$manifest_url"
verify "$work/channel.json" "$manifest_sha" "the Visual Studio channel manifest"

echo "downloading Windows SDK $sdk and CRT $crt"
"$work/xwin/xwin" --accept-license --log-level warn --cache-dir "$work/cache" --http-retry 3 \
    --manifest "$work/channel.json" --arch x86_64 --variant desktop \
    --sdk-version "$sdk" --crt-version "$crt" splat --output "$work/splat"
got=$(python3 "$root/scripts/rt/winsdk.py" digest "$work/splat")
if [ "$got" != "$tree" ]; then
    echo "install_winsdk.sh: the installed SDK differs from the pinned one: digest $got, expected $tree" >&2
    exit 1
fi
# Moved in whole, the stamp last: a directory with a stamp is complete.
( cd "$work/splat" && tar -cf - . ) | ( cd "$dest" && tar -xf - )
printf '%s\n' "$stamp" > "$dest/iron-winsdk.txt"
echo "Windows SDK $sdk and CRT $crt installed at $dest"
