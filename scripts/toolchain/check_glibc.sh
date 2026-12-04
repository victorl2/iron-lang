#!/bin/bash
# check_glibc.sh - check which systems a Linux toolchain bundle runs on.
#
# Every program and shared library in the bundle may need at most the given
# glibc version, and the tools no shared library other than glibc's own:
# libstdc++ and libgcc are linked into them. A bundle that needs a newer glibc than its
# users have does not start there ("version `GLIBC_2.38' not found"), so
# the toolchain workflow fails on this instead of publishing it.
#
# usage: scripts/toolchain/check_glibc.sh <bundle-dir> <max-glibc>
#   e.g. scripts/toolchain/check_glibc.sh out/iron-toolchain-23.1.2-2-linux-x86_64 2.28
#
# Needs readelf (binutils).
set -euo pipefail

if [ $# -ne 2 ]; then
    sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
bundle=$1 max=$2
command -v readelf >/dev/null || { echo "check_glibc.sh: readelf not found (install binutils)" >&2; exit 2; }

# newer <a> <b>: is version a newer than version b?
newer() {
    [ "$1" != "$2" ] && [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -n 1)" = "$1" ]
}

bad=0 checked=0 highest=0
while IFS= read -r -d '' f; do
    [ -L "$f" ] && continue
    # ELF files only: the resource directory is mostly headers and archives.
    [ "$(head -c 4 "$f" | od -An -c | tr -d ' ')" = '177ELF' ] || continue
    dynamic=$(readelf -d "$f" 2>/dev/null) || continue
    grep -q 'NEEDED' <<<"$dynamic" || continue     # static, or an object file
    checked=$((checked + 1))
    rel=${f#"$bundle"/}

    need=$(readelf -V "$f" 2>/dev/null | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -Vu | tail -n 1)
    if [ -n "$need" ]; then
        newer "$need" "$highest" && highest=$need
        if newer "$need" "$max"; then
            echo "check_glibc.sh: $rel needs glibc $need (limit $max)" >&2
            bad=1
        fi
    fi
    while read -r lib; do
        case "$lib" in
            libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|libresolv.so.*|libutil.so.*|ld-linux*.so.*) ;;
            libstdc++.so.6|libgcc_s.so.1)
                # Fine for a runtime linked into the user's program (the
                # shared sanitizer runtimes), not for a tool of the bundle.
                case "$rel" in
                    lib/clang/*) ;;
                    *) echo "check_glibc.sh: $rel needs the shared library $lib" >&2; bad=1;;
                esac;;
            *) echo "check_glibc.sh: $rel needs the shared library $lib" >&2; bad=1;;
        esac
    done < <(sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' <<<"$dynamic")
done < <(find "$bundle" -type f -print0)

if [ "$checked" -eq 0 ]; then
    echo "check_glibc.sh: no dynamically linked programs in $bundle" >&2
    exit 1
fi
[ "$bad" -eq 0 ] || exit 1
echo "ok: $checked programs and libraries in $(basename "$bundle") need glibc $highest or older (limit $max)"
