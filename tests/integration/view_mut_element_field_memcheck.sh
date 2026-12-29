#!/usr/bin/env bash
# A field of an element assigned through a writable view (#2296), under
# valgrind. tests/integration/v4/regressions/view_mut_element_field_*.iron:
# each is accepted in the three modes, prints its .expected lines, reads
# and writes no invalid memory and leaks nothing, in the unchecked build and
# with --release, --debug and --no-optimize. Before, the store went into a
# loaded copy of the element: the element kept a released String, an
# integer kept its old value behind a view parameter, and the new value
# leaked.
# Usage: view_mut_element_field_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "view_mut_element_field_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

runs=0
for f in "${TESTS}"/integration/v4/regressions/view_mut_element_field_*.iron; do
    [ -e "${f}" ] || continue
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error, leak or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    runs=$((runs + 1))
done
[ "${runs}" -ge 11 ] || fail "only ${runs} programs found"

echo "view_mut_element_field_memcheck OK (${runs} programs run clean, each in four builds)"
