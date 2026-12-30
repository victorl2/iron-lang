#!/usr/bin/env bash
# Exercise each bundle script up to extraction, without a network or SDK.
set -euo pipefail
rt=$(cd "$(dirname "$0")/../../scripts/rt" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export IRON_TOOLCHAIN="$tmp" PATH="$tmp/bin:$PATH" JOBS=1 OPENSSL_NO_ASM=1
unset OPENSSL_VERSION OPENSSL_SHA256
mkdir -p "$tmp/bin"
echo 'llvm test' > "$tmp/toolchain.txt"
for tool in clang xcrun dumpbin; do
    printf '#!/bin/sh\necho stub\n' > "$tmp/bin/$tool"
done
# Select the native Windows path, which is the only one that builds TLS.
printf '#!/bin/sh\necho MINGW64_NT\n' > "$tmp/bin/uname"
cat > "$tmp/bin/curl" <<'SH'
#!/bin/sh
while [ "$#" -gt 1 ]; do
    if [ "$1" = -o ]; then out=$2; shift; fi
    shift
done
echo "$1" >> "$attempts"
case "$1" in
    https://github.com/*) printf wrong ;;
    *) printf abc ;;
esac > "${out:-/dev/stdout}"
SH
cat > "$tmp/bin/tar" <<'SH'
#!/bin/sh
echo "reached tar" >&2
exit 66
SH
chmod +x "$tmp/bin/"*

# Skip the Linux prerequisites so the first download is OpenSSL.
work="$tmp/work-linux-x86_64"
mkdir -p "$work/musl/lib" "$work/builtins/lib/linux"
touch "$work/musl/lib/libc.a" "$work/builtins/lib/linux/libclang_rt.builtins-x86_64.a"

export attempts="$tmp/attempts"
bundle() {
    : > "$attempts"
    bash "$rt/build_${1}_bundle.sh" "$1-x86_64" test "$tmp" > "$tmp/log" 2>&1 && {
        echo "unexpected success building $1" >&2
        exit 1
    }
    status=$?
}

for platform in linux macos windows; do
    bundle "$platform"
    if grep -q 'reached tar' "$tmp/log" || ! grep -q 'no address delivered openssl-' "$tmp/log"; then
        echo "$platform did not refuse the unchecked archive" >&2
        cat "$tmp/log" >&2
        exit 1
    fi
done

# A different release needs its own digest, even with an old cache.
export OPENSSL_VERSION=3.5.0
mkdir -p "$work/openssl/lib"
touch "$work/openssl/lib/libssl.a"
bundle linux
grep -q 'OPENSSL_SHA256' "$tmp/log"
test ! -s "$attempts"

# SHA-256 of "abc". Only the second address has the requested bytes.
export OPENSSL_SHA256=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
bundle linux
test "$status" = 66
test "$(wc -l < "$attempts")" -eq 2
grep -q 'reached tar' "$tmp/log"

# Reuse an installation only for the release and digest that built it.
. "$rt/openssl_source.sh"
record_openssl_source "$work/openssl"
openssl_cached "$work/openssl"
openssl_sha256=other
if openssl_cached "$work/openssl"; then
    echo "accepted a cache entry with another digest" >&2
    exit 1
fi
echo "bundle OpenSSL OK"
