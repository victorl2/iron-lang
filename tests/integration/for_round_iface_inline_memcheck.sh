#!/usr/bin/env bash
# A `for` loop over a list of interface values whose round runs a method
# that changes the element of the round where it is, when the implementor
# lies in the interface value (#2327), under valgrind:
#   for_round_iface_inline/*.iron    a function, a method or a `var`
#       parameter the round reaches calls, on the element by its position,
#       a method that replaces a String, a list or an interface value the
#       element owns, or grows a list of it. The implementor is small, or
#       the only one of its interface (which then lies in the interface
#       value whatever its size), so the variable is the bytes of the
#       element and went on naming what the method released: each program
#       read freed memory (replaced_then_changed.iron did not: it holds the
#       round to the value it started with once the element is replaced).
#       The hold of the round is now told where the variable is, and the
#       end of the method gives the round the element again, as it does
#       for the copy of an implementor kept in its column (#2218): the
#       variable reads what the method left, without the checker, with
#       --release, --debug and --no-optimize, without a memory error or a
#       leak. A build without the checker accepts each; with --borrow-check=on each is
#       E0377. owns_nothing*.iron: no implementor owns anything, and the
#       hold is written out all the same, since it is what the end of the
#       method goes by (#2516).
#   for_round_iface_inline_gaps/*.iron    what this does not reach, pinned:
#       accepted in every mode, reads freed memory. A fixture that runs
#       clean has been closed and moves to the directory above.
# Usage: for_round_iface_inline_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "for_round_iface_inline_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

read_again=0
for f in "${TESTS}"/integration/for_round_iface_inline/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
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
    (cd "${work}" && cp "${f}" "${name}.iron" && "${IRONC}" build --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    # The hold of the round is told of the variable's own bytes.
    grep -qE '_fcp[0-9]+ = \(void \*\)&\(\([A-Za-z0-9_]+ \*\)&[A-Za-z0-9_]+\)->data;' "${work}/.iron-build/${name}.c" ||
        fail "no round tells its hold where the variable is: ${f}"
    grep -qE 'IRON_ROUND_REFRESH\(' "${work}/.iron-build/${name}.c" ||
        fail "no method gives the round its element again: ${f}"
    read_again=$((read_again + 1))
done
[ "${read_again}" -ge 14 ] || fail "only ${read_again} fixtures found"

gaps=0
for f in "${TESTS}"/integration/for_round_iface_inline_gaps/*.iron; do
    [ -e "${f}" ] || continue   # none left: #2473 closed the last one
    name="gap_$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" ||
            { echo "${out}"; fail "a known gap is now rejected (${mode:-default}): say so on its issue and move it: ${f}"; }
    done
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    [ "$?" -eq 77 ] && grep -q 'Invalid read' "${work}/${name}.vg" ||
        fail "a known gap runs clean: move it to for_round_iface_inline: ${f}"
    gaps=$((gaps + 1))
done

echo "for_round_iface_inline_memcheck OK (${read_again} loops read what a method left in an element that lies in the interface value, in four builds; known gaps: ${gaps})"
