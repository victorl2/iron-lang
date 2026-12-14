#!/usr/bin/env bash
# fetch_verified.sh - download one file from the first address that answers
# and accept it only when its SHA-256 is the expected one.
#
# usage: scripts/rt/fetch_verified.sh <sha256> <output-file> <url>...
#
# The addresses are tried in order. One that does not connect, answers with
# an error, or delivers other bytes is passed over with a line on standard
# error, and the next is tried. Exit status 0 when the output file exists
# and has the expected SHA-256, 1 when no address delivered it (the output
# file is then absent), 2 for wrong usage.
#
# environment:
#   FETCH_CONNECT_TIMEOUT  seconds to wait for a connection (default 20)
set -euo pipefail
if [ $# -lt 3 ]; then
    echo "usage: fetch_verified.sh <sha256> <output-file> <url>..." >&2
    exit 2
fi
want=$1 out=$2
shift 2
case "$want" in
    *[!0-9a-f]*) echo "fetch_verified.sh: not a SHA-256 in lowercase hexadecimal: $want" >&2; exit 2;;
esac
[ "${#want}" -eq 64 ] || { echo "fetch_verified.sh: not a SHA-256 in lowercase hexadecimal: $want" >&2; exit 2; }

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1
}

tmp="$out.part"
for url in "$@"; do
    rm -f "$tmp"
    if ! curl -fsSL --connect-timeout "${FETCH_CONNECT_TIMEOUT:-20}" --max-time 600 -o "$tmp" "$url"; then
        echo "fetch_verified.sh: no download from $url" >&2
        continue
    fi
    got=$(sha256_of "$tmp")
    if [ "$got" != "$want" ]; then
        echo "fetch_verified.sh: $url delivered SHA-256 $got, expected $want" >&2
        continue
    fi
    mv "$tmp" "$out"
    exit 0
done
rm -f "$tmp" "$out"
echo "fetch_verified.sh: no address delivered $(basename "$out") with SHA-256 $want" >&2
exit 1
