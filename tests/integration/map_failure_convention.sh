#!/usr/bin/env bash
# map_failure_convention.sh: Map reports a missing key by the standard
# library convention (#1874).
#
#   accept/find    find(key) -> V?: a copy of the value or null, for every
#                  kind of value a map copies out, with keys that are
#                  temporaries and keys that have an owner, through a shared
#                  handle, in a readonly method and in a generic function
#   panics.iron    get(key) of a missing key, for a value the map copies
#                  and for a value it lends: the program stops with the
#                  message, the Iron line of the call and the hint (one run
#                  per `-- @case NAME` line)
#   reject/*       find where it has no answer to give (a value the map
#                  lends, a value type that is already optional, a set) and
#                  a V? used as the V, by error code (first line:
#                  `-- expect: E0NNN`)
#
# The accepted program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, run, and compared
# with its .expected file; both builds also run under valgrind when it is
# installed, which is what shows a copy that was not released or a key that
# was dropped twice. The panics are run from both builds.
#
# Usage: map_failure_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/map_failure"
WORK="$(mktemp -d -t iron-map-failure-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

file="${SRC}/accept/find.iron"
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
        note "find: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/find_${build}" > build.log 2>&1; then
        note "find: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "find: ${build} build has a diagnostic"; fi
    "./find_${build}" > out.txt 2>&1 || note "find: ${build} exits non-zero"
    if ! diff -u "${SRC}/accept/find.expected" out.txt > diff.txt; then
        note "find: ${build} output differs"; head -40 diff.txt
    fi
    if command -v valgrind > /dev/null 2>&1; then
        valgrind --quiet --error-exitcode=97 --leak-check=full "./find_${build}" > vg.txt 2>&1 \
            || { note "find: valgrind (${build})"; tail -30 vg.txt; }
    fi
done

cp "${SRC}/panics.iron" panics.iron
cases=0
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} panics.iron -o "${WORK}/panics_${build}" > build.log 2>&1; then
        note "panics: ${build} build"; head -20 build.log; continue
    fi
    # With a name that is no case the program runs to its end.
    if [ "$(./panics_${build} none 2>&1 | head -2 | tr '\n' '|')" != "before|after 0|" ]; then
        note "panics (${build}): the program does not run to its end without a case"
    fi
    while IFS= read -r entry; do
        line="${entry%%:*}"
        name="$(echo "${entry#*@case }" | xargs)"
        cases=$((cases + 1))
        status=0
        bash -c "./panics_${build} ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
        if [ "${status}" = "0" ]; then note "${name} (${build}): the program did not stop"; continue; fi
        if [ "$(cat out.txt)" != "before" ]; then
            note "${name} (${build}): stdout is not just 'before'"; head -5 out.txt
        fi
        if [ "$(head -1 err.txt)" != "iron: key not found in map" ]; then
            note "${name} (${build}): wanted 'iron: key not found in map'"; head -5 err.txt
        fi
        if ! grep -qxF "  site: panics.iron:${line}" err.txt; then
            note "${name} (${build}): wanted the site panics.iron:${line}"; head -5 err.txt
        fi
        if ! grep -qxF "  hint: check with has(key) first, or use find(key) or get_or(key, default)" err.txt; then
            note "${name} (${build}): wanted the hint"; head -5 err.txt
        fi
    done < <(grep -n -- '-- @case ' panics.iron | grep -v '^[0-9]*:--')
done
if [ "${cases}" -lt 18 ]; then note "only ${cases} panic cases ran (9 expected per build)"; fi

rejects=0
for file in "${SRC}"/reject/*.iron; do
    name="$(basename "${file}" .iron)"
    want="$(head -1 "${file}" | sed -n 's/^-- expect: \(E[0-9]*\)$/\1/p')"
    if [ -z "${want}" ]; then note "reject/${name}: no '-- expect: E0NNN' first line"; continue; fi
    rejects=$((rejects + 1))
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
if [ "${rejects}" -lt 9 ]; then note "only ${rejects} rejected programs ran (9 expected)"; fi
# Each refusal of find says why and names has and get.
for name in find_optional_value find_interface_value find_interface_list_value find_nocopy_value \
            find_generic_lent_value; do
    "${IRONC}" check "${SRC}/reject/${name}.iron" > check.log 2>&1 || true
    grep -q "'find' is not available on 'Map\[" check.log \
        || { note "${name}: the message does not name the map"; head -12 check.log; }
    grep -qF "test has(key), then read the value with get(key)" check.log \
        || { note "${name}: no help naming has and get"; head -12 check.log; }
done
"${IRONC}" check "${SRC}/reject/find_optional_value.iron" > check.log 2>&1 || true
grep -q "an absent key and a key mapped to null would both answer null" check.log \
    || { note "find_optional_value: no reason"; head -12 check.log; }
"${IRONC}" check "${SRC}/reject/find_nocopy_value.iron" > check.log 2>&1 || true
grep -q "the map lends its values and never copies them" check.log \
    || { note "find_nocopy_value: no reason"; head -12 check.log; }

if [ "${fail}" != "0" ]; then exit 1; fi
echo "map_failure_convention OK (${cases} panic runs, ${rejects} rejected programs)"
