#!/usr/bin/env bash
# decimal.sh: the Decimal type of the standard library (#1900).
#
#   reference.iron   every operation and every rounding mode against cases
#                    computed by Python's decimal (gen_cases.py, a fixed
#                    seed): at least 300000 cases, none may differ, in a
#                    debug and in a --release build
#   basics.iron      the limits, the scale of each result, the rounding
#                    modes, a chain with `try`, a Decimal as a key of a Map
#                    and an item of a Set, every error (basics.expected)
#   panics.iron      a scale outside 0..18 stops the program with its
#                    message (one run per `-- @case NAME | MESSAGE` line,
#                    from both builds)
#   private.iron     the fields and the helpers of the library are private
#
# The accepted programs are checked with the borrow checker on and strict
# (no diagnostic allowed); the debug build of basics also runs under
# valgrind when it is installed, and so does the reference over 20000 cases.
#
# Usage: decimal.sh IRONC_BIN REPO_ROOT [SEED [COUNT]]
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SEED="${3:-1900}"
COUNT="${4:-8000}"
SRC="${ROOT}/tests/integration/decimal"
WORK="$(mktemp -d -t iron-decimal-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

python3 "${SRC}/gen_cases.py" "${SEED}" "${COUNT}" > cases.txt
head -20000 cases.txt > cases_short.txt

for name in reference basics; do
    file="${SRC}/${name}.iron"
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
    for build in debug release; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/${name}_${build}" > build.log 2>&1; then
            note "${name}: ${build} build"; head -20 build.log; continue
        fi
        if grep -E "^(warning|error)" build.log; then note "${name}: ${build} build has a diagnostic"; fi
    done
done

total=0
for build in debug release; do
    [ -x "./reference_${build}" ] || continue
    if ! "./reference_${build}" cases.txt > ref.txt 2>&1; then
        note "reference: ${build} run"; head -45 ref.txt
    fi
    last="$(tail -1 ref.txt)"
    case "${last}" in
        *" cases, 0 failed") total="${last%% *}" ;;
        *) note "reference: ${build}: ${last}" ;;
    esac
    # Every operation is in the sample.
    if grep -E '^cases:' ref.txt | grep -qE '=0( |$)'; then
        note "reference: an operation has no case"; grep -E '^cases:' ref.txt
    fi
    if [ "${COUNT}" -ge 8000 ] && [ "${total}" -lt 300000 ]; then
        note "reference: only ${total} cases"
    fi
    [ -x "./basics_${build}" ] || continue
    "./basics_${build}" > out.txt 2>&1 || note "basics: ${build} exits non-zero"
    if ! diff -u "${SRC}/basics.expected" out.txt > diff.txt; then
        note "basics: ${build} output differs"; head -40 diff.txt
    fi
done
if command -v valgrind > /dev/null 2>&1 && [ -x ./basics_debug ] && [ -x ./reference_debug ]; then
    valgrind --quiet --error-exitcode=97 --leak-check=full ./basics_debug > vg.txt 2>&1 \
        || { note "basics: valgrind"; tail -30 vg.txt; }
    valgrind --quiet --error-exitcode=97 --leak-check=full ./reference_debug cases_short.txt > vg.txt 2>&1 \
        || { note "reference: valgrind"; tail -30 vg.txt; }
fi

cp "${SRC}/panics.iron" panics.iron
grep -- '-- @case ' panics.iron | grep -v '^--' | sed 's/.*-- @case //' > panic_cases.txt
runs=0
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} panics.iron -o "${WORK}/panics_${build}" > build.log 2>&1; then
        note "panics: ${build} build"; head -20 build.log; continue
    fi
    while IFS= read -r spec; do
        name="$(echo "${spec%%|*}" | xargs)"
        message="$(echo "${spec#*|}" | sed 's/^ *//; s/ *$//')"
        runs=$((runs + 1))
        status=0
        bash -c "./panics_${build} ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
        if [ "${status}" = "0" ]; then note "${name} (${build}): the program did not stop"; continue; fi
        if [ "$(cat out.txt)" != "before" ]; then
            note "${name} (${build}): stdout is not just 'before'"; head -5 out.txt
        fi
        line="$(grep -nF -- "-- @case ${name} |" panics.iron | cut -d: -f1)"
        if ! grep -qxF "  site: panics.iron:${line}" err.txt; then
            note "${name} (${build}): wanted caller line ${line}"; head -5 err.txt
        fi
        if ! grep -qF "${message}" err.txt; then
            note "${name} (${build}): wanted '${message}'"; head -5 err.txt
        fi
    done < panic_cases.txt
done
if [ "${runs}" -lt 14 ]; then note "only ${runs} panic runs (7 expected per build)"; fi

if "${IRONC}" check "${SRC}/private.iron" > private.log 2>&1; then
    note "private: the program is accepted"
fi
if [ "$(grep -c '^error\[E0320\]' private.log)" != "5" ] || [ "$(grep -c '^error' private.log)" != "5" ]; then
    note "private: wanted five E0320 and nothing else"; head -40 private.log
fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "decimal OK (${total} reference cases, ${runs} panic runs)"
