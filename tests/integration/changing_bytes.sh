#!/usr/bin/env bash
# Bytes that change while a program reads them through a view (#3610).
#
# Another process can write a file that is mapped, so a byte may not be the
# same in two reads. A program may then see either byte, or stop; it may not
# read or write outside its memory. changing_bytes/flip.c changes a byte after
# the first instruction of the reader, after the second, and so on to its end.
# Each program runs as `ironc build` makes it and with C that is not
# optimized, where every read the generated C names is a read of its own.
# Usage: changing_bytes.sh IRONC_BIN SOURCE_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$2" && pwd)/tests/integration/changing_bytes"
fail() { echo "FAIL: $*"; exit 1; }

if [ "$(uname -s) $(uname -m)" != "Linux x86_64" ]; then
    echo "changing_bytes OK: SKIP, it needs the single step of x86-64 Linux"
    exit 0
fi
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
tc="$("${IRONC}" toolchain path)/bin"
"${tc}/clang" -std=gnu17 -O1 -c "${HERE}/flip.c" -o "${work}/flip.o" &&
    "${tc}/llvm-ar" rcs "${work}/libflip.a" "${work}/flip.o" || fail "building flip.c"

cd "${work}" || exit 1
count=0
for src in "${HERE}"/*.iron; do
    name="$(basename "${src}" .iron)"
    for flags in "" "-O0"; do
        IRON_CC_FLAGS="${flags}" "${IRONC}" build "-L${work}" -lflip "${src}" -o "${name}" \
            > build.log 2>&1 || { cat build.log; fail "building ${name} ${flags}"; }
        out="$("./${name}" 2>&1)" || fail "${name} ${flags:-as built}: ${out}"
        echo "${name} ${flags:-as built}: ${out}"
        count=$((count + 1))
    done
done
[ "${count}" -ge 2 ] || fail "no programs"
echo "changing_bytes OK (${count} runs)"
