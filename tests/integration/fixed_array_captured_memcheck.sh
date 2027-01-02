#!/usr/bin/env bash
# An element of an array of fixed size or a bounded vector that a closure,
# a task or a turn of a parallel `for` captures, or that is a parameter, is
# read where the array lies (#1768, #2295, #2330, #2428). The generated C
# used to name a temporary holding the whole array that the capturing
# function never declared, and the C compiler refused programs that
# `ironc check` accepts.
#
#   fixed_array_captured/*.iron   each family of the issues: a closure that
#       changes or reads a field, a nested element or an interface value
#       through an element, calls a method on a `shared` element, a closure
#       that outlives its function and reads the `val` array it captured
#       (its environment owns a copy of the elements), an array of
#       interface values given by value beside a function value, the turns
#       of a parallel `for`, a task. Each builds in the default and the
#       release build, prints its .expected, and runs under valgrind with
#       no memory error and no leak. (Built with --borrow-check=off: the
#       checker refuses the array given beside a function value that
#       changes it, E0377, and what is built without it must run right.)
# Usage: fixed_array_captured_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "fixed_array_captured_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
dir="${TESTS}/integration/fixed_array_captured"

count=0
for f in "${dir}"/*.iron; do
    name="$(basename "${f}" .iron)"
    for flag in "" "--release"; do
        (cd "${work}" && "${IRONC}" build --borrow-check=off "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "memory error, leak or stop (${flag:-default}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs (${flag:-default}): ${f}"; }
    done
    count=$((count + 1))
done
[ "${count}" -ge 10 ] || fail "only ${count} fixtures found"

# fixed_array_place_check/*.iron   an element of an array of fixed size in
#     an element of a list is assigned: the list index is checked before
#     the element that is replaced is read. A *_stops program has a list
#     index past the end: it stops with "index out of bounds" and reads
#     nothing outside the list first. The others print their .expected.
checks=0
for f in "${TESTS}/integration/fixed_array_place_check"/*.iron; do
    name="$(basename "${f}" .iron)"
    for flag in "" "--release"; do
        (cd "${work}" && "${IRONC}" build --borrow-check=off "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
        case "${name}" in
        *_stops)
            valgrind -q "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg" &&
                fail "does not stop (${flag:-default}): ${f}"
            grep -q "index out of bounds" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "stops without the index error (${flag:-default}): ${f}"; }
            if grep -qE "== (Invalid (read|write)|Use of uninitialised|Conditional jump)" "${work}/${name}.vg"; then
                cat "${work}/${name}.vg"; fail "memory error before the stop (${flag:-default}): ${f}"
            fi
            ;;
        *)
            valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "memory error, leak or stop (${flag:-default}): ${f}"; }
            ;;
        esac
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs (${flag:-default}): ${f}"; }
    done
    checks=$((checks + 1))
done
[ "${checks}" -ge 6 ] || fail "only ${checks} place-check fixtures found"

echo "fixed_array_captured_memcheck OK (${count} programs and ${checks} place checks, default and release, under valgrind)"
