#!/usr/bin/env bash
# A `for` loop over a list of interface values whose variable is handed
# down to code that changes the element of the round where it is, and is
# read there before the method that changes it has ended (#2328), under
# valgrind.
#
# The variable is the round's copy of a large implementor (#2218). The copy
# is given the element again when a method that changes the element ends,
# not while it runs, so code under that method that was handed the variable
# reads the copy as it was. What the copy names is kept by the call that
# hands it down, as the parts of every interface value lent by value are
# (#2032, #2088): a String, a handle and a function value are retained; a
# list, a map, a set and what an object, an optional or an enum payload owns
# are pinned. So each program of for_round_iface_handed does one of two
# things, without the checker, with --release, --debug and --no-optimize:
#   reads_*.iron    the method replaces a part that is retained: the callee
#       reads the value as it was when the call was made, and the program
#       runs to its end without a memory error or a leak;
#   stops_*.iron    the method grows or replaces a part that is pinned: the
#       program stops there with the panic of the pin, after printing what
#       the rounds before it printed, and valgrind reports nothing;
#   stops_nocopy_*.iron    the implementor is declared nocopy, so there is
#       one of it and the callee may not read a copy of it that the element
#       has left behind (#2391): the program stops when the method that
#       changes the element is entered, whatever that method releases, with
#       "an object that is in use was changed".
# No program reads freed memory. The variable is handed down by value
# (through one call, two, a recursion, a function value, a generic
# function, a nested loop), as the receiver of a readonly method, as the
# argument of a method called on the element itself, as an earlier argument
# of a call whose later argument changes the element, and as the binding of
# a type match; the implementor is plain, has a drop block, is nocopy or
# owns a Mutex. A build without the checker accepts each program; with
# --borrow-check=on and strict each is E0377.
# Usage: for_round_iface_handed_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "for_round_iface_handed_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0

LENT_LIST_CHANGED='stops_argument_of_method_list stops_by_value_list stops_by_value_map \
    stops_drop_by_value_list stops_drop_receiver_list stops_function_value_list \
    stops_generic_list stops_later_argument_list stops_lock_by_value_list \
    stops_nested_loop_list stops_passed_on_list stops_receiver_list \
    stops_receiver_map stops_recursion_list'
reads=0
stops=0
for f in "${TESTS}"/integration/for_round_iface_handed/*.iron; do
    name="$(basename "${f}" .iron)"
    expected="${f%.iron}.expected"
    [ -f "${expected}" ] || fail "no expected output: ${f}"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        rm -f "${work}/${name}.bin"
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        case "${name}" in
        reads_*)
            valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
            rc=$?
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
            ;;
        stops_*)
            # The leak check is off: the program stops with what it owns.
            valgrind -q --error-exitcode=77 --leak-check=no \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
            rc=$?
            [ "${rc}" -ne 0 ] && [ "${rc}" -ne 77 ] ||
                { cat "${work}/${name}.vg"; fail "did not stop (${flavor:-default}, exit ${rc}): ${f}"; }
            grep -q '^==' "${work}/${name}.vg" &&
                { cat "${work}/${name}.vg"; fail "memory error before the stop (${flavor:-default}): ${f}"; }
            case "${name}" in
            stops_nocopy_*) why='^iron: an object that is in use was changed' ;;
            *) why='^iron: list changed while a pointer to one of its elements is in use' ;;
            esac
            # The method that changes the element writes inside a list the
            # element owns: it is stopped before the statement that
            # writes, before the pin of the list is asked (#2384).
            case " ${LENT_LIST_CHANGED} " in *" ${name} "*) why='^iron: a value that is in use was changed' ;; esac
            grep -q "${why}" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "stopped for another reason (${flavor:-default}): ${f}"; }
            ;;
        *) fail "a fixture is named reads_ or stops_: ${f}" ;;
        esac
        cmp -s "${work}/${name}.out" "${expected}" ||
            { diff "${work}/${name}.out" "${expected}"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    (cd "${work}" && cp "${f}" "${name}.iron" && "${IRONC}" build --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    # The shape under test: the round reads a copy of a large implementor.
    grep -qE '_fc[0-9]+\.[A-Za-z0-9_]+ = ' "${work}/.iron-build/${name}.c" ||
        fail "no round reads a copy of a large implementor: ${f}"
    case "${name}" in reads_*) reads=$((reads + 1)) ;; *) stops=$((stops + 1)) ;; esac
done
[ "${reads}" -ge 10 ] && [ "${stops}" -ge 24 ] || fail "only ${reads} reads_ and ${stops} stops_ fixtures found"

echo "for_round_iface_handed_memcheck OK (${reads} programs read the value as it was at the call and ${stops} stop at the change, in four builds, none reads freed memory)"
