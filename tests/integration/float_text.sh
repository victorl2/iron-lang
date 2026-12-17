#!/usr/bin/env bash
# float_text.sh: Float as text (#1820).
#
#   round_trip.iron   negative zero prints its sign, the text of every Float
#                     (20000 bit patterns, the special values among them;
#                     test_float_text does 300000 in C)
#                     reads back as the same value, only the spellings the
#                     formatter writes are read, and to_fixed prints a fixed
#                     number of decimals, correctly rounded
#   panics.iron       to_fixed with a negative number of decimals stops the
#                     program with the message, the Iron line of the call
#                     and the number (one run per
#                     `-- @case NAME | HEADLINE | DETAIL` line)
#
# The accepted program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, run, and compared
# with its .expected file; the debug build also runs under valgrind when it
# is installed. The panics are run from both builds.
#
# Usage: float_text.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/float_text"
WORK="$(mktemp -d -t iron-float-text-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

file="${SRC}/round_trip.iron"
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
        note "round_trip: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/round_trip_${build}" > build.log 2>&1; then
        note "round_trip: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "round_trip: ${build} build has a diagnostic"; fi
    "./round_trip_${build}" > out.txt 2>&1 || note "round_trip: ${build} exits non-zero"
    if ! diff -u "${SRC}/round_trip.expected" out.txt > diff.txt; then
        note "round_trip: ${build} output differs"; head -40 diff.txt
    fi
done
if command -v valgrind > /dev/null 2>&1 && [ -x "${WORK}/round_trip_debug" ]; then
    valgrind --quiet --error-exitcode=97 --leak-check=full ./round_trip_debug > vg.txt 2>&1 \
        || { note "round_trip: valgrind"; tail -30 vg.txt; }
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
if [ "${cases}" -lt 6 ]; then note "only ${cases} panic cases ran (3 expected per build)"; fi

# The JSON form of the panic (IRON_PANIC_FORMAT=json).
if [ -x ./panics_debug ]; then
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug minus_one > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"to_fixed_negative_decimals","site":{.*},"decimals":-1}$' err.txt \
        || { note "to_fixed: JSON panic"; head -3 err.txt; }
fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "float_text OK (${cases} panic runs)"
