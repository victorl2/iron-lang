#!/usr/bin/env bash
# string_failure_convention.sh: String and the views report failure by the
# standard library convention (#1874).
#
#   accept/positions   positions and ranges at both ends of a text, the
#                      Int? of index_of and rindex_of (and of a view's
#                      index_of), byte_at_or outside the text, repeat 0 and
#                      from_byte of 0 and 255
#   panics.iron        every position, range, count and byte value that is
#                      refused. Each used to be a shorter or empty text or
#                      -1; each must stop the program with the message, the
#                      Iron line of the call, and the index or range and the
#                      length, the count, or the value (one run per
#                      `-- @case NAME | HEADLINE | DETAIL` line)
#   reject/*           an Int? used as the Int that index_of used to give,
#                      by error code (first line: `-- expect: E0NNN`)
#
# The accepted program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, run, and compared
# with its .expected file; the debug build also runs under valgrind when it
# is installed. The panics are run from both builds.
#
# Usage: string_failure_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/string_failure"
WORK="$(mktemp -d -t iron-string-failure-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

file="${SRC}/accept/positions.iron"
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
        note "positions: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/positions_${build}" > build.log 2>&1; then
        note "positions: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "positions: ${build} build has a diagnostic"; fi
    "./positions_${build}" > out.txt 2>&1 || note "positions: ${build} exits non-zero"
    if ! diff -u "${SRC}/accept/positions.expected" out.txt > diff.txt; then
        note "positions: ${build} output differs"; head -40 diff.txt
    fi
done
if command -v valgrind > /dev/null 2>&1 && [ -x "${WORK}/positions_debug" ]; then
    valgrind --quiet --error-exitcode=97 --leak-check=full ./positions_debug > vg.txt 2>&1 \
        || { note "positions: valgrind"; tail -30 vg.txt; }
fi

cp "${SRC}/panics.iron" panics.iron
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
    done < <(grep -n -- '-- @case ' panics.iron | grep -v '^[0-9]*:--')
done
if [ "${cases}" -lt 50 ]; then note "only ${cases} panic cases ran (25 expected per build)"; fi

# The JSON form of the two new panics (IRON_PANIC_FORMAT=json).
if [ -x ./panics_debug ]; then
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug repeat_negative > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"repeat_negative_count","site":{.*},"count":-1}$' err.txt \
        || { note "repeat: JSON panic"; head -3 err.txt; }
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug from_byte_256 > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"from_byte_range","site":{.*},"value":256}$' err.txt \
        || { note "from_byte: JSON panic"; head -3 err.txt; }
fi

for file in "${SRC}"/reject/*.iron; do
    name="$(basename "${file}" .iron)"
    want="$(head -1 "${file}" | sed -n 's/^-- expect: \(E[0-9]*\)$/\1/p')"
    if [ -z "${want}" ]; then note "reject/${name}: no '-- expect: E0NNN' first line"; continue; fi
    for mode in "--borrow-check=off" "--borrow-check=strict"; do
        if "${IRONC}" check ${mode} "${file}" > check.log 2>&1; then
            note "reject/${name}: accepted ${mode}"; continue
        fi
        got="$(grep -o '^error\[E[0-9]*\]' check.log | sort -u | tr -d '\n')"
        if [ "${got}" != "error[${want}]" ]; then
            note "reject/${name}: wanted ${want} alone, got ${got} ${mode}"; head -12 check.log
        fi
    done
done
# The -1 test of a migrating program is told what to write instead.
"${IRONC}" check "${SRC}/reject/index_of_compared_unchecked.iron" > check.log 2>&1 || true
grep -q 'check it first, as in `x != null and x < v`' check.log \
    || { note "index_of_compared_unchecked: no help"; head -12 check.log; }

"${IRONC}" check "${SRC}/reject/rindex_of_arithmetic.iron" > check.log 2>&1 || true
grep -q 'the other operand may be null: check it first' check.log \
    || { note "rindex_of_arithmetic: no help"; head -12 check.log; }

if [ "${fail}" != "0" ]; then exit 1; fi
echo "string_failure_convention OK (${cases} panic runs)"
