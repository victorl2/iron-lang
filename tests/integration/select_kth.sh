#!/usr/bin/env bash
# select_kth.sh: Math.select_kth (#3268).
#
#   reference.iron   every index of sorted, reversed, tied, random and
#                    single-element inputs against a full sort, that the
#                    two sides and the elements are kept, and that nothing
#                    outside the range moves; poor_pivots.py makes the
#                    inputs that reach the sort select_kth falls back to
#   panics.iron      an index outside the range, an empty range included,
#                    stops the program with the index and the length (one run
#                    per `-- @case NAME | DETAIL` line)
#
# The reference is checked with the borrow checker on and strict (no
# diagnostic allowed). Both programs run from four builds: debug and
# --release, with the checker off and on. The debug build of the reference
# also runs under valgrind when it is installed.
#
# Usage: select_kth.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/select_kth"
WORK="$(mktemp -d -t iron-select-kth-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${SRC}/reference.iron" > check.log 2>&1 || [ -s check.log ]; then
        note "--borrow-check=${mode} reports"; head -20 check.log
    fi
done

grep -- '-- @case ' "${SRC}/panics.iron" | sed 's/.*-- @case //' > cases.txt
python3 "${SRC}/poor_pivots.py" 100 1000 5000 > poor.txt
checks=0
runs=0
stops=0
for build in debug release; do
    for mode in off on; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        what="${build}, borrow check ${mode}"
        built=1
        for name in reference panics; do
            if ! "${IRONC}" build ${flag} "--borrow-check=${mode}" "${SRC}/${name}.iron" -o "${WORK}/${name}" > build.log 2>&1; then
                note "${name}: build (${what})"; head -20 build.log; built=0
            fi
        done
        if [ "${built}" = "0" ]; then continue; fi
        ./reference poor.txt > out.txt 2>&1 || note "reference exits non-zero (${what})"
        last="$(tail -1 out.txt)"
        case "${last}" in
            *" checks, 0 failed") checks="${last%% *}" ;;
            *) note "reference (${what})"; head -25 out.txt ;;
        esac
        if [ "${checks}" -lt 20000 ]; then note "only ${checks} checks (${what})"; fi
        if [ "${build}${mode}" = "debugoff" ] && command -v valgrind > /dev/null 2>&1; then
            valgrind --quiet --error-exitcode=97 --leak-check=full ./reference poor.txt > vg.txt 2>&1 \
                || { note "reference: valgrind"; tail -30 vg.txt; }
        fi
        while IFS= read -r spec; do
            name="$(echo "${spec%%|*}" | xargs)"
            detail="$(echo "${spec#*|}" | xargs)"
            stops=$((stops + 1))
            status=0
            bash -c "./panics ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
            if [ "${status}" = "0" ]; then note "${name} (${what}): the program did not stop"; continue; fi
            if [ "$(cat out.txt)" != "before" ]; then
                note "${name} (${what}): stdout is not just 'before'"; head -5 out.txt
            fi
            for wanted in "iron: index out of bounds" "${detail}"; do
                if ! grep -qF -- "${wanted}" err.txt; then
                    note "${name} (${what}): wanted '${wanted}'"; head -5 err.txt
                fi
            done
        done < cases.txt
        runs=$((runs + 1))
    done
done
if [ "${runs}" != "4" ] || [ "${stops}" != "16" ]; then note "${runs} of 4 builds and ${stops} of 16 stops ran"; fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "select_kth OK (${checks} checks and ${stops} stops from ${runs} builds)"
