#!/usr/bin/env bash
# A type match whose subject is `xs.get(i)` or `xs.get_unchecked(i)` on a
# list of interface values that can be copied (#2409), under valgrind.
# The subject was a view of the element with nothing to keep it: an arm
# that assigned the element, cleared the list or called a function that
# did read the buffers of the value it had matched after they were freed.
# The subject is copied for the match, as it is for `match xs[i]`.
#   type_match_get/*.iron   the list is a local, a parameter, a global, a
#       field of the receiver or of an element of another list, what a map
#       lends, an element of a list of lists or an array of fixed size (a
#       list that is the result of a call is read in place); the
#       arms replace the element or empty the list (an assignment, clear,
#       a function they call) and read the value they matched afterwards,
#       or leave by return, break or continue. Every mode accepts each.
#       Built without the checker, with --release, --debug and
#       --no-optimize, each prints its expected output and runs without a
#       memory error or a leak. copy_drop_blocks.iron and the fixtures with
#       an implementor that has a `copy` and a `drop` block print one drop
#       for the element and one for each copy.
# Usage: type_match_get_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "type_match_get_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

count=0
for f in "${TESTS}"/integration/type_match_get/*.iron; do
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
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    count=$((count + 1))
done
[ "${count}" -ge 17 ] || fail "only ${count} fixtures found"
echo "type_match_get_memcheck OK (${count} programs)"
