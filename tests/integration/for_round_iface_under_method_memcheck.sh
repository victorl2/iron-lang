#!/usr/bin/env bash
# A `for` loop over a list of interface values that starts inside a method
# of its own element (#2473), under valgrind:
#   for_round_iface_under_method/*.iron    a method that changes its
#       receiver runs on an element of the list (called on the element by
#       its position, on a `var` parameter that was given it, with the list
#       a global or a field), and the method, another method of the
#       receiver or a function it hands `self` to loops over the list and
#       changes the receiver in the round of its own element. The
#       implementor lies in the interface value (it is small, or the only
#       one of its interface), so the variable was a copy of bytes the
#       method went on changing through `self`: each program read freed
#       memory, and each showed the numbers the
#       round started with where the same program with an implementor kept
#       in its column showed the ones the method left. Such a round now
#       reads its element where it lies, as it did for the column: in the
#       unchecked mode, with --release, --debug and --no-optimize, without a
#       memory error or a leak. A build without the checker accepts each; with
#       --borrow-check=on and strict the call that runs the method is E0377
#       (a call through an interface has the clashes of the methods that
#       implement it).
#   for_round_iface_under_method_stops/*.iron    code such a round runs
#       assigns the element the method is running on, or another element in
#       a way that would move it: the receiver pin of the method stops the
#       program, without a memory error.
# Usage: for_round_iface_under_method_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "for_round_iface_under_method_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

in_place=0
for f in "${TESTS}"/integration/for_round_iface_under_method/*.iron; do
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
    # The read of the element notes whether a method is running on it, and
    # a read of the variable is then a read of the element.
    grep -qE '_fr[0-9]+ = iron_recv_row_is_pinned\(' "${work}/.iron-build/${name}.c" ||
        fail "no round asks whether a method is running on its element: ${f}"
    grep -qE '= _fr[0-9]+ \? [A-Za-z0-9_]+_read_ref\(&_fd[0-9]+\) : ' "${work}/.iron-build/${name}.c" ||
        fail "no read of the variable is a read of the element: ${f}"
    in_place=$((in_place + 1))
done
[ "${in_place}" -ge 18 ] || fail "only ${in_place} fixtures found"

stops=0
for f in "${TESTS}"/integration/for_round_iface_under_method_stops/*.iron; do
    name="stop_$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -ne 0 ] && [ "${rc}" -ne 77 ] || { cat "${work}/${name}.vg"; fail "not stopped (${flavor:-default}, exit ${rc}): ${f}"; }
        grep -q 'an interface value was replaced while one of its methods is running' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "not stopped by the receiver pin (${flavor:-default}): ${f}"; }
        grep -qE 'Invalid (read|write|free)' "${work}/${name}.vg" &&
            { cat "${work}/${name}.vg"; fail "memory error before the stop (${flavor:-default}): ${f}"; }
    done
    stops=$((stops + 1))
done
[ "${stops}" -ge 2 ] || fail "only ${stops} stop fixtures found"

echo "for_round_iface_under_method_memcheck OK (${in_place} loops under a method of their element read the element where it lies, in four builds; ${stops} stopped by the receiver pin)"
