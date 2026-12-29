#!/usr/bin/env bash
# A view of a part of the variable of a `for` loop over interface values
# keeps what it points into until the round ends (#2505), under valgrind.
# The variable of such a loop reads its element where the element lies
# once a method has changed it (#2218, #2327, #2473), so a view of a String
# or of a list in it pointed into what the element owned when the view was
# made, and a build without the checker read freed memory after the next change in
# place.
#   for_round_iface_view/kept_*.iron    a view of a String in the variable
#       (made of the variable narrowed by `is`, of the binding of an arm of
#       a type match, of an element of a list or of an array in it, by a
#       function that returns a view of its argument, as a slice, in the
#       header of an inner loop) is read after the String was replaced, by
#       a statement of the method the round runs under, by a method of the
#       receiver, by a function, by a function value. Accepted by a default
#       build, or, where what the view is of is a part of a global and code
#       that is called changes it, rejected there with E0377 alone (#2840,
#       an error of every build); --no-borrow-check builds each, and it runs
#       in four builds without a memory error or a leak: the view reads the
#       text it was made of. With the checker on each is E0377.
#   for_round_iface_view/runs_*.iron    the list is changed after the last
#       read of its view: accepted in the three modes, and the keep ends
#       where the view is last read, so nothing stops.
#   for_round_iface_view/quiet_*.iron   a round that changes nothing but its
#       own locals: the generated C has no keep.
#   for_round_iface_view_stops/*.iron   a view of a list in the variable is
#       read after the list was replaced or grew out of its buffer: the
#       program stops at the pin of the keep, without a memory error. A
#       unchecked build accepts each or rejects it with E0377 alone (#2840).
#   for_round_iface_view_stops/builder_*.iron   the bytes of a
#       StringBuilder in the variable are read after the builder grew out
#       of its buffer or was finished (#2883): the program stops at the pin
#       of the keep, with the panic of a builder (#2539).
# fixtures.py in for_round_iface_view writes the programs.
# Usage: for_round_iface_view_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
# Accepted without the checker, or rejected with E0377 alone when the view
# is of a part of a global that code which is called changes (#2840).
every=0
default_check() {
    local out
    out="$("${IRONC}" check "$1" 2>&1)" && return 0
    grep -q 'error\[E0377\]' <<< "${out}" && [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
        { echo "${out}"; fail "rejected without the checker, not by E0377 alone: $1"; }
    every=$((every + 1))
}
command -v valgrind > /dev/null 2>&1 || { echo "for_round_iface_view_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

kept=0
runs=0
quiet=0
for f in "${TESTS}"/integration/for_round_iface_view/*.iron; do
    name="$(basename "${f}" .iron)"
    kind="${name%%_*}"
    if [ "${kind}" = "kept" ]; then
        default_check "${f}"
    else
        out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    fi
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)"
        rc=$?
        if [ "${kind}" = "kept" ]; then
            [ "${rc}" -ne 0 ] || fail "accepted (${mode}): ${f}"
            grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
        else
            [ "${rc}" -eq 0 ] || { echo "${out}"; fail "rejected (${mode}): ${f}"; }
        fi
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build --no-borrow-check ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    (cd "${work}" && cp "${f}" "${name}.iron" && "${IRONC}" build --no-borrow-check --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    c="${work}/.iron-build/${name}.c"
    case "${kind}" in
        kept)
            grep -qE 'iron_view_keep_(string|list)\(' "${c}" || fail "no view has a keep: ${f}"
            grep -q 'iron_view_keeps_end(' "${c}" || fail "the keeps have no end: ${f}"
            kept=$((kept + 1)) ;;
        runs)
            grep -q 'iron_view_keep_list(' "${c}" || fail "no view of a list has a keep: ${f}"
            runs=$((runs + 1)) ;;
        quiet)
            grep -qE 'iron_view_keep|_view_keeps' "${c}" && fail "a round that changes nothing keeps something: ${f}"
            quiet=$((quiet + 1)) ;;
        *) fail "a fixture of no kind: ${f}" ;;
    esac
done
[ "${kept}" -ge 17 ] || fail "only ${kept} kept fixtures found"
[ "${runs}" -ge 3 ] || fail "only ${runs} runs fixtures found"
[ "${quiet}" -ge 1 ] || fail "only ${quiet} quiet fixtures found"

stops=0
builders=0
for f in "${TESTS}"/integration/for_round_iface_view_stops/*.iron; do
    name="stop_$(basename "${f}" .iron)"
    default_check "${f}"
    for mode in "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build --no-borrow-check ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -ne 0 ] && [ "${rc}" -ne 77 ] || { cat "${work}/${name}.vg"; fail "not stopped (${flavor:-default}, exit ${rc}): ${f}"; }
        pin='list changed while a pointer to one of its elements is in use'
        case "${name}" in
            stop_builder_*) pin='StringBuilder changed while a for loop is reading the element it is in'
                            [ "${flavor}" != "" ] || builders=$((builders + 1)) ;;
        esac
        grep -q "${pin}" "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin (${flavor:-default}): ${f}"; }
        grep -qE 'Invalid (read|write|free)' "${work}/${name}.vg" &&
            { cat "${work}/${name}.vg"; fail "memory error before the stop (${flavor:-default}): ${f}"; }
    done
    stops=$((stops + 1))
done
[ "${stops}" -ge 18 ] || fail "only ${stops} stop fixtures found"
[ "${builders}" -ge 10 ] || fail "only ${builders} stop fixtures with a builder found"

echo "for_round_iface_view_memcheck OK (${kept} views of a String read the text they were made of, ${runs} end their keep at the last read, ${quiet} keep nothing, in four builds; ${stops} stopped by the pin, ${builders} of them by that of a builder; ${every} of them rejected on every build)"
