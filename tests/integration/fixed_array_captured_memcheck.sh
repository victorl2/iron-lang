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
#       no memory error and no leak.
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
        (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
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

echo "fixed_array_captured_memcheck OK (${count} programs, default and release, under valgrind)"
