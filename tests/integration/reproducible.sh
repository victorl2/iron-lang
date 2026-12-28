#!/usr/bin/env bash
# reproducible.sh: the reductions, the solve and the random streams of
# `math` (#3271).
#
#   reference.iron   against reference.py, which computes the same lines from
#                    the definitions in the manual: draws, sums, solutions
#                    and thresholds to the bit, with one, two and four
#                    threads. What the serial and the parallel order give
#                    differently is printed at the end, not judged.
#   mrg32k3a.iron    the older generator as a compatibility fixture
#   panics.iron      what the caller could have ruled out stops the program
#                    (one run per `-- @case NAME | MESSAGE` line)
#
# The programs are checked with the borrow checker on and strict (no
# diagnostic allowed) and run from four builds: debug and --release, with
# the checker off and on. The debug build also runs under valgrind when it
# is installed.
#
# Usage: reproducible.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/reproducible"
WORK="$(mktemp -d -t iron-reproducible-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

python3 "${SRC}/reference.py" main > main.expected
python3 "${SRC}/reference.py" mrg32k3a > mrg32k3a.expected
lines="$(cat main.expected mrg32k3a.expected | wc -l | tr -d ' ')"
if [ "${lines}" -lt 300 ]; then note "only ${lines} expected lines"; fi

for name in reference mrg32k3a panics; do
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${SRC}/${name}.iron" > check.log 2>&1 || [ -s check.log ]; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
done

grep -- '-- @case ' "${SRC}/panics.iron" | sed 's/.*-- @case //' > cases.txt
runs=0
stops=0
for build in debug release; do
    for mode in off on; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        what="${build}, borrow check ${mode}"
        built=1
        for name in reference mrg32k3a panics; do
            if ! "${IRONC}" build ${flag} "--borrow-check=${mode}" "${SRC}/${name}.iron" -o "${WORK}/${name}" > build.log 2>&1; then
                note "${name}: build (${what})"; head -20 build.log; built=0
            fi
        done
        if [ "${built}" = "0" ]; then continue; fi
        for threads in 1 2 4; do
            ./reference "${threads}" > out.txt 2>&1 || note "reference exits non-zero (${what}, ${threads} threads)"
            grep '^#' out.txt > differences.txt || true
            grep -v '^#' out.txt > main.txt || true
            if ! diff main.txt main.expected > diff.txt; then
                note "reference (${what}, ${threads} threads)"; cut -c1-200 diff.txt | head -20
            fi
            runs=$((runs + 1))
        done
        ./mrg32k3a > mrg.txt 2>&1 || note "mrg32k3a exits non-zero (${what})"
        if ! diff mrg.txt mrg32k3a.expected > diff.txt; then note "mrg32k3a (${what})"; head -20 diff.txt; fi
        if [ "${build}${mode}" = "debugoff" ] && command -v valgrind > /dev/null 2>&1; then
            valgrind --quiet --error-exitcode=97 --leak-check=full ./reference 2 > vg.txt 2>&1 \
                || { note "reference: valgrind"; tail -30 vg.txt; }
        fi
        while IFS='|' read -r name message; do
            name="$(echo "${name}" | xargs)"
            message="$(echo "${message}" | xargs)"
            stops=$((stops + 1))
            status=0
            bash -c "./panics ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
            if [ "${status}" = "0" ]; then note "${name} (${what}): the program did not stop"; continue; fi
            if [ "$(cat out.txt)" != "before" ]; then
                note "${name} (${what}): stdout is not just 'before'"; head -5 out.txt
            fi
            if ! grep -qF -- "${message}" err.txt; then
                note "${name} (${what}): wanted '${message}'"; head -5 err.txt
            fi
        done < cases.txt
    done
done
if [ "${runs}" != "12" ] || [ "${stops}" != "12" ]; then note "${runs} of 12 runs and ${stops} of 12 stops"; fi

if [ "${fail}" != "0" ]; then exit 1; fi
cat differences.txt
echo "reproducible OK (${lines} lines, ${runs} runs with 1, 2 and 4 threads, ${stops} stops)"
