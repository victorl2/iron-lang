#!/usr/bin/env bash
# The start value of a reduce is the accumulator's own (#2616), under
# valgrind. A temporary start value was copied into the accumulator and
# dropped by the caller after the stage, so its drop block ran twice where
# the stage was not lowered as a loop.
#   reduce_start/*.iron   each case runs a stage and the loop it stands
#       for and counts the drop blocks both run: a temporary start value
#       over lists of every kind (stack, heap, empty, of objects, of
#       interface values, a fixed array), a start value of every kind that
#       holds an object with a drop block, both lowerings of a reduce, and
#       the temporaries of map, filter and forEach, start values read
#       from a part, an element, a parameter or given to an optional, and
#       an object given to an accumulator of an interface type (#2378).
#       Every mode accepts each.
#       Built without the checker, with --release, --debug and
#       --no-optimize, each prints its expected output (no MISMATCH line)
#       and runs without a memory error or a leak.
# Usage: reduce_start_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
TESTS="$(cd "$2" && pwd)"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "reduce_start_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

count=0
for f in "${TESTS}"/integration/reduce_start/*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" ||
            { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        if grep -q MISMATCH "${work}/${name}.out"; then
            grep MISMATCH "${work}/${name}.out"
            fail "a stage ran other drop blocks than its loop (${flavor:-default}): ${f}"
        fi
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    count=$((count + 1))
done
[ "${count}" -ge 6 ] || fail "only ${count} fixtures found"
echo "reduce_start_memcheck OK (${count} programs)"
