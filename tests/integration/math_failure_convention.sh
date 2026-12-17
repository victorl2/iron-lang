#!/usr/bin/env bash
# math_failure_convention.sh: Math reports failure by the standard library
# convention (#1875).
#
#   accept/ranges   the ranges random_int and random_float accept, at their
#                   ends: one value, the whole of Int, bounds whose
#                   difference is larger than any Float; NaN and infinity
#                   outside a domain, and sign(NaN)
#   panics.iron     every range that is refused. random_int used to answer
#                   min and random_float a value outside the range, NaN or
#                   infinity; each must stop the program with the message,
#                   the Iron line of the call and both bounds (one run per
#                   `-- @case NAME | HEADLINE | DETAIL` line)
#
# The accepted program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, run, and compared
# with its .expected file; the debug build also runs under valgrind when it
# is installed. The panics are run from both builds.
#
# Usage: math_failure_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/math_failure"
WORK="$(mktemp -d -t iron-math-failure-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

file="${SRC}/accept/ranges.iron"
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
        note "ranges: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/ranges_${build}" > build.log 2>&1; then
        note "ranges: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "ranges: ${build} build has a diagnostic"; fi
    "./ranges_${build}" > out.txt 2>&1 || note "ranges: ${build} exits non-zero"
    if ! diff -u "${SRC}/accept/ranges.expected" out.txt > diff.txt; then
        note "ranges: ${build} output differs"; head -40 diff.txt
    fi
done
if command -v valgrind > /dev/null 2>&1 && [ -x "${WORK}/ranges_debug" ]; then
    valgrind --quiet --error-exitcode=97 --leak-check=full ./ranges_debug > vg.txt 2>&1 \
        || { note "ranges: valgrind"; tail -30 vg.txt; }
fi

cp "${SRC}/panics.iron" panics.iron
grep -n -- '-- @case ' panics.iron | grep -v '^[0-9]*:--' > cases.txt
cases=0
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} panics.iron -o "${WORK}/panics_${build}" > build.log 2>&1; then
        note "panics: ${build} build"; head -20 build.log; continue
    fi
    while IFS= read -r entry; do
        line="${entry%%:*}"
        spec="${entry#*@case }"
        name="$(echo "${spec%%|*}" | xargs)"
        rest="${spec#*|}"
        headline="$(echo "${rest%%|*}" | sed 's/^ *//; s/ *$//')"
        detail="$(echo "${rest#*|}" | sed 's/^ *//; s/ *$//')"
        cases=$((cases + 1))
        status=0
        bash -c "./panics_${build} ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
        if [ "${status}" = "0" ]; then note "${name} (${build}): the program did not stop"; continue; fi
        if [ "$(cat out.txt)" != "before" ]; then
            note "${name} (${build}): stdout is not just 'before'"; head -5 out.txt
        fi
        if [ "$(head -1 err.txt)" != "iron: ${headline}" ]; then
            note "${name} (${build}): wanted 'iron: ${headline}'"; head -5 err.txt
        fi
        if ! grep -qxF "  site: panics.iron:${line}" err.txt; then
            note "${name} (${build}): wanted the site panics.iron:${line}"; head -5 err.txt
        fi
        if ! grep -qxF "  ${detail}" err.txt; then
            note "${name} (${build}): wanted '${detail}'"; head -5 err.txt
        fi
    done < cases.txt
done
if [ "${cases}" -lt 30 ]; then note "only ${cases} panic cases ran (15 expected per build)"; fi

# The JSON form of the two panics (IRON_PANIC_FORMAT=json). A bound that is
# not finite is a string, since JSON has no such number.
if [ -x ./panics_debug ]; then
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug int_reversed > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"random_int_range","site":{.*},"min":5,"max":3}$' err.txt \
        || { note "random_int: JSON panic"; head -3 err.txt; }
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug float_fraction > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"random_float_range","site":{.*},"min":0.5,"max":0.25}$' err.txt \
        || { note "random_float: JSON panic"; head -3 err.txt; }
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug float_inf_min > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"random_float_range","site":{.*},"min":"-inf","max":0}$' err.txt \
        || { note "random_float: JSON panic with a bound that is not finite"; head -3 err.txt; }
fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "math_failure_convention OK (${cases} panic runs)"
