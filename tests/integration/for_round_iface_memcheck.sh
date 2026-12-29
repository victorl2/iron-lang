#!/usr/bin/env bash
# A `for` loop over a list of interface values whose round runs code that
# assigns an element of the list (#2218), under valgrind:
#   for_round_iface/*.iron    a function, a method or a function value the
#       round calls assigns another element (giving it another implementor
#       and back, which compacts the column of a large implementor and
#       reuses a slot of it) or the element of the round itself; the list
#       is a global, a field of the receiver or a `var` parameter; the
#       variable is read by a method, by the arm of a type match, by a
#       function it is lent to, by copy(), in a nested loop, and after
#       return, continue and break. A build without the checker accepts each (with
#       --borrow-check=on each is E0377). The variable
#       is a copy of the element: the round reads a large implementor out
#       of a slot of its own and holds the element, so each program prints
#       the values of the element each round started with, in the default
#       mode, with --release, --debug and --no-optimize, without a memory
#       error or a leak. Before, each printed the values of another object,
#       or stopped.
#   for_round_iface/inplace_*.iron, assign_then_inplace.iron    code the
#       round runs changes the element of the round where it is (a method
#       that changes its receiver, called on the element by its position,
#       or a `var` parameter given the element). The copy would go on
#       naming what the method released, so the round is given the element
#       again when the method ends and reads what it left, as it did when
#       it read the column; a round that starts under such a method reads
#       the element where it is. An element that was replaced is not read
#       again: the round keeps the value it started with.
#   for_round_iface_quiet_unassigned.iron    no code assigns an element of
#       such a list: the generated code holds nothing and copies nothing.
#   for_round_iface_quiet_round.iron    elements are assigned, by a function
#       no loop calls: only rounds that can run code that changes a place
#       that is not a local would hold, and here none does.
# Usage: for_round_iface_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "for_round_iface_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

run_four() {     # FILE NAME EXPECTED
    local f="$1" name="$2" expected="$3" flavor rc
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${expected}" ||
            { diff "${work}/${name}.out" "${expected}"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
}

held=0
for f in "${TESTS}"/integration/for_round_iface/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    # (inplace_under_method.iron, where the loop runs inside the method
    # that changes the element, as well: a call through an interface has
    # the clashes of the methods that implement it, #2473.)
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
    done
    run_four "${f}" "${name}" "${f%.iron}.expected"
    (cd "${work}" && cp "${f}" "${name}.iron" && "${IRONC}" build --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    # The round reads a large implementor out of its own slot, and holds
    # the element where an implementor owns something.
    grep -qE '_fc[0-9]+\.[A-Za-z0-9_]+ = ' "${work}/.iron-build/${name}.c" ||
        fail "no round reads a copy of a large implementor: ${f}"
    grep -qE 'iron_round_hold\(' "${work}/.iron-build/${name}.c" ||
        fail "no round holds its element: ${f}"
    held=$((held + 1))
done
[ "${held}" -ge 25 ] || fail "only ${held} fixtures found"

for quiet in for_round_iface_quiet_unassigned for_round_iface_quiet_round; do
    f="${TESTS}/integration/${quiet}.iron"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    (cd "${work}" && cp "${f}" "${quiet}.iron" && "${IRONC}" build --emit-c "${quiet}.iron" > "${quiet}.log" 2>&1) ||
        { cat "${work}/${quiet}.log"; fail "does not build: ${f}"; }
    grep -qE 'iron_round_hold\(|_fc[0-9]+' "${work}/.iron-build/${quiet}.c" &&
        fail "a round that needs neither holds its element or copies it: ${f}"
    run_four "${f}" "${quiet}" "${f%.iron}.expected"
done

echo "for_round_iface_memcheck OK (${held} loops whose round assigns an element read the element they started with in four builds, the rounds that need no hold take none)"
