#!/usr/bin/env bash
# csv.sh: the `csv` module of the standard library (#3377).
#
#   api.iron       every operation of the reader and the writer, every error,
#                  and a file written, read, mapped and added to
#   typed.iron     records read into objects: every type of a field, a column
#                  too few, every wrong field of a record at once, and what
#                  CsvWriter wrote of random values read back
#   fold.iron      CsvReader.fold and count: the records and the errors of
#                  next(), from a text, a file and a map
#   refused.iron   a field read after the next record, and a writer that is
#                  not finished, which the compiler refuses
#
# What the reader makes of every kind of input is the matter of
# tests/fuzz/csv_fuzz.py.
#
# The first three are checked with the borrow checker on and strict (no
# diagnostic allowed) and run from four builds: debug and --release, with the checker
# off and on. The debug builds also run under valgrind when it is installed.
#
# Usage: csv.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/csv"
WORK="$(mktemp -d -t iron-csv-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

for mode in on strict; do
    for program in api typed fold; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${SRC}/${program}.iron" > check.log 2>&1 || [ -s check.log ]; then
            note "${program}.iron: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
done

"${IRONC}" check --borrow-check=on "${SRC}/refused.iron" > refused.log 2>&1 && note "refused.iron is accepted"
for code in E0370 E0315; do
    grep -q "${code}" refused.log || { note "refused.iron: no ${code}"; head -20 refused.log; }
done

runs=0
for program in api typed fold; do
    for build in debug release; do
        for mode in off on; do
            flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
            what="${program}.iron, ${build}, borrow check ${mode}"
            if ! "${IRONC}" build ${flag} "--borrow-check=${mode}" "${SRC}/${program}.iron" -o "${WORK}/program" > build.log 2>&1; then
                note "build (${what})"; head -20 build.log; continue
            fi
            ./program . > out.txt || note "exits non-zero (${what})"
            if ! cmp -s "${SRC}/${program}.expected" out.txt; then
                note "${what} differs"; diff "${SRC}/${program}.expected" out.txt | head -20 || true
            fi
            runs=$((runs + 1))
            if [ "${build}" = "debug" ] && command -v valgrind > /dev/null 2>&1; then
                valgrind --quiet --error-exitcode=97 --leak-check=full ./program . > out.txt 2> vg.txt \
                    || { note "valgrind (${what})"; tail -30 vg.txt; }
            fi
        done
    done
done
if [ "${runs}" != "12" ]; then note "only ${runs} of 12 builds ran"; fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "csv OK (${runs} builds)"
