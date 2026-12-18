#!/usr/bin/env bash
# An element changed under the `for` loop that reads it (#1538), under
# valgrind:
#   compile_fail/borrow/for_element_*.iron   each is rejected (E0377) with
#       --borrow-check=on and with strict, and in the default mode as it is
#       written. What the same program does when it is built without the
#       rule:
#     for_element_by_*   carry //iron:borrow: the change is made by
#       something the body of the loop calls (a function, a method, a
#       closure a callee runs, a `drop` block, the callee's own loop).
#       Without the hint the default mode accepts them.
#     the others         carry no hint: an error on every build. The change
#       is a statement of the body of the loop. Nothing but
#       --no-borrow-check builds them.
#     Built so, every one fails at run time: the loop variable is read
#     after the element it is was replaced, which valgrind reports as an
#     invalid read, or the program stops at a bounds check on the stale
#     value. The rejection stands for a real failure. If code generation
#     comes to keep the loop variable alive, this fails and the rule can be
#     relaxed.
#     The exception is a fixture whose second line says "A default build
#     keeps": the variable is only lent to the function that replaces the
#     element, or matched by the arm that calls it, and is not read again
#     afterwards, so the keep of the operand and the hold of the subject,
#     taken on the element, are enough (#2136). The checker still rejects
#     it. Built without the hint it runs to its end with no memory error
#     and no leak. for_element_by_type_match is one of them since the
#     later round of its loop finds the array of the implementor a later
#     element was given (#2236).
#     for_element_by_view_* and for_element_view_* are the same for a loop
#     over a view of the list and for an element written through a
#     writable view (#2204).
#     A fixture whose header says "Without the rule the pin of the loop
#     stops it" is one whose list is added to under a loop over a view of
#     it made in the loop header: that loop is the loop over the list and
#     pins it (#2357), so the program stops there and reads nothing freed.
#     for_element_shared_field* (a `shared` list kept in a field, changed
#     in the body of its loop: an error on every build) and
#     for_element_by_shared_field_method, _by_interface_*, _by_function_*
#     (the change is made by a method of the owner of such a list, by a
#     method called through an interface, by a function value read out of
#     a field or a list: an error with the checker) are the routes of
#     #2135. for_element_by_function_value_lent is kept in a default build.
#     for_element_by_*_global_loop*, _method_loop* and
#     for_element_by_view_fixed_function_value, _view_fixed_global_loop
#     (#2261): the loop over an array of fixed size or a bounded vector is
#     in the function that is given the function value that changes it.
#     for_element_by_fixed_global_loop_arm is kept in a default build.
#     for_element_by_interface_bounded_*, _array_*, _fixed_next_round and
#     for_element_by_function_value_bounded_drained (#2288): a loop over a
#     bounded vector or an array of fixed size, which no pin protects. The
#     vector is emptied or loses an element, a place around the array is
#     given another value or the list on the way to it loses the element,
#     by a method called through an interface or a function value; or an
#     element is ended after the round is done with its variable, and the
#     next round reads it as the loop copied it.
#   borrow_accept/for_element_near_misses.iron, for_view_near_misses.iron,
#   for_route_near_misses.iron, for_route_callee_near_misses.iron,
#   for_fixed_callee_loop_near_misses.iron, for_unpinned_near_misses.iron
#       accepted in the three modes, print their expected output and run
#       without a memory error or a leak.
#   borrow_for_element_gaps/*.iron   what the rule does not follow (a
#       function value that replaces an element of a list behind `self`, a
#       view kept in a `var`): accepted with strict, and the program reads
#       freed memory. When one comes to be rejected this fails: move the
#       fixture to compile_fail/borrow.
# Usage: borrow_for_element_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_for_element_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

always=0
called=0
kept=0
for f in "${TESTS}"/compile_fail/borrow/for_element_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    case "${name}" in
        for_element_by_*)
            grep -q '^ *//iron:borrow' "${f}" || fail "a change made by a callee needs the hint: ${f}"
            (cd "${work}" && "${IRONC}" check "${name}.iron" > "${name}.log" 2>&1) ||
                { cat "${work}/${name}.log"; fail "rejected in the default mode without the hint: ${f}"; }
            (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
                { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
            called=$((called + 1)) ;;
        *)
            grep -q '^ *//iron:borrow' "${f}" && fail "an error on every build needs no hint: ${f}"
            (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) &&
                fail "builds in the default mode: ${f}"
            (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
                { cat "${work}/${name}.log"; fail "does not build with --no-borrow-check: ${f}"; }
            always=$((always + 1)) ;;
    esac
    if grep -q '^-- A default build keeps' "${f}"; then
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "said to be kept in a default build, and a memory error, a leak or a failure at run time (exit ${rc}): ${f}"; }
        kept=$((kept + 1))
        continue
    fi
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { [ "${rc}" -eq 134 ] && grep -q 'index out of bounds' "${work}/${name}.vg"; } ||
        { [ "${rc}" -eq 134 ] && grep -q '^-- Without the rule the pin of the loop stops it' "${f}" &&
          grep -q '^iron: list changed while a pointer to one of its elements is in use' "${work}/${name}.vg"; } ||
        { cat "${work}/${name}.vg"; fail "no failure at run time (exit ${rc}): ${f}"; }
done
[ "${always}" -ge 30 ] || fail "only ${always} fixtures that are errors on every build"
[ "${called}" -ge 59 ] || fail "only ${called} fixtures of a change made by a callee"
[ "${kept}" -eq 6 ] || fail "${kept} fixtures said to be kept in a default build, expected 6"

for near in for_element_near_misses for_view_near_misses for_route_near_misses \
            for_route_callee_near_misses for_fixed_callee_loop_near_misses \
            for_unpinned_near_misses; do
    f="${TESTS}/integration/borrow_accept/${near}.iron"
    [ -f "${f}" ] || fail "missing fixture: ${f}"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o near.bin > near.log 2>&1) ||
            { cat "${work}/near.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/near.bin" > "${work}/near.out" 2> "${work}/near.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/near.vg" ] ||
            { cat "${work}/near.vg"; fail "memory error, leak or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/near.out" "${f%.iron}.expected" ||
            { diff "${work}/near.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
done

gaps=0
for f in "${TESTS}"/integration/borrow_for_element_gaps/*.iron; do
    [ -e "${f}" ] || continue
    name="gap_$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" ||
        { echo "${out}"; fail "a known gap is closed, move the fixture to compile_fail/borrow: ${f}"; }
    (cd "${work}" && "${IRONC}" build "${f}" --borrow-check=strict -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "a known gap no longer fails at run time, make it an accepted fixture: ${f}"; }
    gaps=$((gaps + 1))
done

echo "borrow_for_element_memcheck OK (${always} errors on every build, ${called} with the checker of which ${kept} kept in a default build, near misses clean, ${gaps} known gaps)"
