#!/usr/bin/env bash
# match_value.sh: a match that gives a value (#2036, manual 4.7.1).
#
#   accept/subjects    every kind of subject (enum, Result, integer,
#                      interface) and every form of arm: an expression, a
#                      block ending in its value, a nested match, return,
#                      break and continue; a match in the subject of a match
#   accept/positions   every place a value goes (initializer, assignment,
#                      compound assignment, argument, operand, list,
#                      construction, interpolation, condition, loop list,
#                      subject, lambda, receiver) and the order a statement
#                      with a match in it runs in
#   accept/ownership   strings, lists, objects, optionals, interface values
#                      and a type with a destructor as the value, with arms
#                      that leave before the value exists
#   accept/destructor  a type with a destructor as the value of a match
#                      whose arms give it or return (#2245): the payload of
#                      a subject nothing else owns moves out, in a function
#                      with another error type, a task body and a callback
#   accept/returned_payload  `return match f() { Some(y) -> y }`: the
#                      payload moves to the caller (#2784)
#   accept/unset       the binding holds nothing until an arm has stored
#                      its value: no destructor runs on it before, for an
#                      enum, a tuple, an interface value and a binding a
#                      closure writes; a payload with the binding's own
#                      name; a payload that owns a list
#   reject/*           what is not accepted: each line marked `// E0NNN`
#                      gets exactly that error, and no other line any
#
# Each accepted program is checked with the borrow checker on and strict
# (no diagnostic allowed), built in debug and with --release, run, and its
# output compared with the .expected file; the debug build also runs under
# valgrind when it is installed (no error, no leak). `ironc fmt` leaves an
# accepted program as it is. Each rejected program is checked in the three
# modes.
#
# Usage: match_value.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/match_value"
WORK="$(mktemp -d -t iron-match-value-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

fail=0
note() { echo "FAIL: $*"; fail=1; }

have_valgrind=0
if command -v valgrind > /dev/null 2>&1; then have_valgrind=1; fi

accepted=0
for file in "${SRC}"/accept/*.iron; do
    name="$(basename "${file}" .iron)"
    accepted=$((accepted + 1))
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
        "./${name}_${build}" > out.txt 2>&1 || note "${name}: ${build} exits non-zero"
        if ! diff -u "${SRC}/accept/${name}.expected" out.txt > diff.txt; then
            note "${name}: ${build} output differs"; head -40 diff.txt
        fi
    done
    if [ "${have_valgrind}" = "1" ] && [ -x "${WORK}/${name}_debug" ]; then
        valgrind --quiet --error-exitcode=97 --leak-check=full "./${name}_debug" > vg.txt 2>&1 \
            || { note "${name}: valgrind"; tail -30 vg.txt; }
    fi
    cp "${file}" "${name}.iron"
    if ! "${IRONC}" fmt "${name}.iron" > fmt.log 2>&1; then
        note "${name}: fmt fails"; head -10 fmt.log
    elif ! diff -u "${file}" "${name}.iron" > diff.txt; then
        note "${name}: fmt changes it"; head -40 diff.txt
    fi
done
[ "${accepted}" -ge 3 ] || note "only ${accepted} accepted programs found"

rejected=0
for file in "${SRC}"/reject/*.iron; do
    name="$(basename "${file}" .iron)"
    rejected=$((rejected + 1))
    want="$(grep -noE '// E[0-9]{4}$' "${file}" | sed 's#^\([0-9]*\):// \(E[0-9]*\)#\2@\1#' | paste -sd' ' -)"
    if [ -z "${want}" ]; then note "reject/${name}: no line marked '// E0NNN'"; continue; fi
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        if "${IRONC}" check ${mode} "${file}" > check.log 2>&1; then
            note "reject/${name}: accepted ${mode}"; continue
        fi
        got="$(grep -A1 '^error' check.log | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
               | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' | tr ' ' '\n' | sort -t@ -k2n | paste -sd' ' -)"
        if [ "${got}" != "${want}" ]; then
            note "reject/${name} ${mode}: got [${got}], want [${want}]"
        fi
    done
done
[ "${rejected}" -ge 7 ] || note "only ${rejected} rejected programs found"

if [ "${fail}" != "0" ]; then exit 1; fi
echo "match_value OK (${accepted} accepted, ${rejected} rejected)"
