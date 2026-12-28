#!/usr/bin/env bash
# binary.sh: the `binary` module of the standard library (#3267).
#
#   reference.iron   every reader at every offset of a record (before it,
#                    unaligned, cut short, past its end), and every writer,
#                    against Python's struct (reference.py)
#   fixtures.iron    a synthetic bar and a synthetic trade, whole and cut
#                    short at every byte
#   layouts.iron     records of 40, 8, 24 and 112 bytes that Python packs:
#                    read, written again byte for byte, and cut short at
#                    every byte
#
# All are checked with the borrow checker on and strict (no diagnostic
# allowed) and run from four builds: debug and --release, with the checker
# off and on. The debug builds also run under valgrind when it is installed.
#
# Usage: binary.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/binary"
WORK="$(mktemp -d -t iron-binary-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

python3 "${SRC}/reference.py" gen "${WORK}"
reads="$(wc -l < reads.expected | tr -d ' ')"
if [ "${reads}" -lt 5000 ]; then note "only ${reads} reads"; fi

same() { # same EXPECTED GOT WHAT
    if ! cmp -s "$1" "$2"; then note "$3 differs"; diff "$1" "$2" | head -20 || true; fi
}

compare() { # compare WHAT: the files the two programs left
    same reads.expected reads.txt "$1: reads"
    same written.expected written.bin "$1: written bytes"
    same fixtures.expected fixtures.txt "$1: fixtures"
    same trade.bin trade_written.bin "$1: the trade written"
    same layouts.expected layouts.txt "$1: layouts"
    for name in trades arrivals quotes depths; do
        same "${name}.bin" "${name}_written.bin" "$1: the ${name} written again"
    done
    rm -f layouts.txt ./*s_written.bin reads.txt written.bin fixtures.txt trade_written.bin
}

for name in reference fixtures layouts; do
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${SRC}/${name}.iron" > check.log 2>&1 || [ -s check.log ]; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
done

runs=0
for build in debug release; do
    for mode in off on; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        what="${build}, borrow check ${mode}"
        built=1
        for name in reference fixtures layouts; do
            if ! "${IRONC}" build ${flag} "--borrow-check=${mode}" "${SRC}/${name}.iron" -o "${WORK}/${name}" > build.log 2>&1; then
                note "${name}: build (${what})"; head -20 build.log; built=0
            fi
        done
        if [ "${built}" = "0" ]; then continue; fi
        ./reference "${WORK}" || note "reference exits non-zero (${what})"
        ./fixtures "${WORK}" > fixtures.txt || note "fixtures exits non-zero (${what})"
        ./layouts "${WORK}" > layouts.txt || note "layouts exits non-zero (${what})"
        compare "${what}"
        runs=$((runs + 1))
        if [ "${build}" = "debug" ] && command -v valgrind > /dev/null 2>&1; then
            for name in reference fixtures layouts; do
                valgrind --quiet --error-exitcode=97 --leak-check=full "./${name}" "${WORK}" > "${name}.txt" 2> vg.txt \
                    || { note "${name}: valgrind (${what})"; tail -30 vg.txt; }
            done
            compare "${what}, valgrind"
        fi
    done
done
if [ "${runs}" != "4" ]; then note "only ${runs} of 4 builds ran"; fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "binary OK (${reads} reads, ${runs} builds)"
