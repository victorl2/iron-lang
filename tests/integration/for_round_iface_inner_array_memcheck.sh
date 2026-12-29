#!/usr/bin/env bash
# An inner loop over an array of fixed size or a bounded vector in the
# variable of a `for` loop over interface values reads a copy of the array
# that owns what it copied (#2857), under valgrind. The variable of such a
# loop reads its element where the element lies once a method has changed
# it (#2218, #2327, #2473), and the inner loop read its elements out of
# the bytes of the array as they were when it started, with no count
# taken: once code the round ran had replaced the array, a build without the checker
# read freed memory.
#   for_round_iface_inner_array/kept_*.iron    the array (of Strings, of
#       arrays of Strings; in the variable
#       narrowed by `is`, in an object in a field of it, in an element of
#       a list of it) is replaced in a round of the inner loop, by a
#       function, a function value, a `var` parameter, a statement of the
#       method the round runs under or a method of the receiver. A default
#       build accepts each, or rejects it with E0377 alone (#2840, an
#       error of every build); --no-borrow-check builds each, and it runs
#       in four builds without a memory error or a leak: the inner loop
#       reads what the array held when the loop started. With the checker
#       on each is E0377.
#   for_round_iface_inner_array/quiet_*.iron   a round that changes
#       nothing but its own locals: accepted in the three modes, and the
#       generated C has no copy.
#   for_round_iface_inner_array_stops/*.iron   the elements of the array
#       are or own lists, which the loop pins: the program stops at the
#       pin when the array is replaced, without a memory error. Those of
#       drop_*.iron have a `drop` block: it stops at the guard of the
#       round, before a block runs (#3018).
# fixtures.py in for_round_iface_inner_array writes the programs.
# Usage: for_round_iface_inner_array_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
# Accepted without the checker, or rejected with E0377 alone (#2840).
every=0
default_check() {
    local out
    out="$("${IRONC}" check "$1" 2>&1)" && return 0
    grep -q 'error\[E0377\]' <<< "${out}" && [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
        { echo "${out}"; fail "rejected without the checker, not by E0377 alone: $1"; }
    every=$((every + 1))
}
command -v valgrind > /dev/null 2>&1 || { echo "for_round_iface_inner_array_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

kept=0
quiet=0
for f in "${TESTS}"/integration/for_round_iface_inner_array/*.iron; do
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
    # The copy a loop over an array owns: made by the glue of the array, or
    # written out as the walk that retains what its elements own.
    copies="$(grep -cE '^ +(Iron_BVec_[A-Za-z0-9_]+_copied\(&_v[0-9]+\);|\{ Iron_BVec_[A-Za-z0-9_]+ \*_lent = )' "${c}")"
    case "${kind}" in
        kept)
            [ "${copies}" -ge 1 ] || fail "the inner loop owns no copy: ${f}"
            kept=$((kept + 1)) ;;
        quiet)
            [ "${copies}" -eq 0 ] || fail "a round that changes nothing takes a copy: ${f}"
            quiet=$((quiet + 1)) ;;
        *) fail "a fixture of no kind: ${f}" ;;
    esac
done
[ "${kept}" -ge 15 ] || fail "only ${kept} kept fixtures found"
[ "${quiet}" -ge 1 ] || fail "only ${quiet} quiet fixtures found"

stops=0
for f in "${TESTS}"/integration/for_round_iface_inner_array_stops/*.iron; do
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
        stop='list changed while a pointer to one of its elements is in use'
        case "${name}" in stop_drop_*) stop='a part of a value that is in use was released' ;; esac
        grep -q "${stop}" "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin or the guard (${flavor:-default}): ${f}"; }
        grep -qE 'Invalid (read|write|free)' "${work}/${name}.vg" &&
            { cat "${work}/${name}.vg"; fail "memory error before the stop (${flavor:-default}): ${f}"; }
    done
    stops=$((stops + 1))
done
[ "${stops}" -ge 4 ] || fail "only ${stops} stop fixtures found"

echo "for_round_iface_inner_array_memcheck OK (${kept} inner loops read what the array held when they started, ${quiet} take no copy, in four builds; ${stops} stopped by the pin or the guard; ${every} of them rejected on every build)"
