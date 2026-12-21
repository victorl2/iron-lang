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
#     Built so, the program replaces the element the loop variable is
#     (or a part of it) while the loop runs. The generated code keeps the
#     element for the round wherever the round may run code that replaces
#     it (#2136, #2287), so what the fixture does at run time is one of:
#       clean   it runs to its end with no memory error and no leak: the
#               variable reads the value it had when the round started.
#               Every fixture that is not named below.
#       stops   the element owns a list, a map or a set, which is never
#               copied: its buffer is pinned for the round, and the change
#               that frees or moves it stops the program with the pin's
#               panic (or with an index out of bounds), before anything
#               reads freed memory.
#       fails   not kept, and valgrind reports an invalid read: a loop over
#               an array of fixed size or a bounded vector, which reads out
#               of a copy of its own that owns nothing (#2136).
#     The checker rejects every one of them all the same: the rule does not
#     wait for the variable to be read again, and a keep costs a count or
#     a pin in every round.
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
#     #2135. Built without the rule, the round keeps the element in all but
#     three: two stop at the pin (an inner list) and one loops over a
#     fixed array (#2136).
#     for_element_by_*_global_loop*, _method_loop* and
#     for_element_by_view_fixed_function_value, _view_fixed_global_loop
#     (#2261): the loop over an array of fixed size or a bounded vector is
#     in the function that is given the function value that changes it.
#     Built without the rule, the two over a view and _fixed_global_loop_arm
#     are kept and the other five read freed memory (#2136).
#     for_element_by_interface_bounded_*, _array_*, _fixed_next_round and
#     for_element_by_function_value_bounded_drained (#2288): a loop over a
#     bounded vector or an array of fixed size, which no pin protects. The
#     vector is emptied or loses an element, a place around the array is
#     given another value or the list on the way to it loses the element,
#     by a method called through an interface or a function value; or an
#     element is ended after the round is done with its variable, and the
#     next round reads it as the loop copied it.
#     Built without the rule, all nine read freed memory (#2136).
#     for_element_builder* and for_element_by_builder_* (#2344): the
#     element holds a `StringBuilder`, or is one, that is added to,
#     finished or given another value under the loop, by the body of the
#     loop, a function, a method, a closure, a `drop` block, a method
#     called through an interface or a function value, or by a function
#     the list was lent to under another name. A builder is three
#     numbers: the round keeps nothing of it, and the variable goes on
#     with the address of the buffer the builder left.
#     Built without the rule, seventeen read freed memory; the three
#     whose builder is given another value are stopped by the guard of
#     the round, a builder having a `drop` block (#2382).
#   borrow_accept/for_element_near_misses.iron, for_view_near_misses.iron,
#   for_route_near_misses.iron, for_route_callee_near_misses.iron,
#   for_fixed_callee_loop_near_misses.iron, for_unpinned_near_misses.iron,
#   builder_near_misses.iron, builder_lent_near_misses.iron
#       accepted in the three modes, print their expected output and run
#       without a memory error or a leak.
#   borrow_accept/for_round_keep.iron, function_value_field_list.iron
#       the program of #2287 and its kin: a function value read out of a field, run in a loop over a
#       list behind `self`, a handle or a `var` parameter, replaces the
#       element. Accepted in the three modes (the checker does not follow
#       the function value); the round keeps the element, so it prints
#       what the variable held and runs without a memory error or a leak.
#   borrow_accept/for_round_ends_early.iron   loops that read the
#       variable and then replace the element, which ran before the keep:
#       the keep ends after the last statement that can read the variable,
#       so they run as they did (a pin held to the end of the round would
#       stop them).
#   borrow_for_element_stops/*.iron   the same where the element is or owns a
#       list and the variable, a view bound from it or a pointer into it
#       is read after the change: accepted in the three modes (in the
#       default mode only where the fixture says so), and stopped by the
#       pin's panic with no invalid read.
#   borrow_for_element_drops/*.iron   the same where the element is, or
#       holds in its own bytes, an object with a `drop` block (#2382): the
#       round guards the element, and the change that would run the block
#       under the round stops the program. Accepted in the three modes (in
#       the default mode only where the fixture says so); stopped with
#       `an element that a for loop is reading was released`, or with the
#       panic the fixture names in a `-- Panic:` line (take(), pop()),
#       with no invalid read and before any `drop` block runs: the program
#       prints `before` and no line of a `drop` block after it.
#       The fixtures named loop_* are loops over an array of fixed size
#       or a bounded vector (#2398), which read a copy of the array and
#       guard every element they have not finished reading: a later
#       round's element counts as well.
#   borrow_accept/for_loop_guard_near_misses.iron   what such a loop goes
#       on doing: an element whose round is over replaced, the list the
#       array lies in grown, a bounded vector that gains elements.
#   borrow_accept/for_loop_guard_exact.iron   the guard stops what releases
#       an object with a `drop` block and nothing else: a null slot filled,
#       a list stage whose function replaces what it was handed already.
#   borrow_accept/for_loop_guard_parked.iron   a value replaced under a
#       match or an operation that holds it is released when the hold
#       ends, once the round is done with its variable: no stop, over an
#       array of fixed size and over a list.
#   borrow_accept/for_loop_guard_value_parameter.iron   a loop over an
#       array in the bytes of a parameter taken by value (the array, a
#       field, a receiver, the parameter of a function value) takes no
#       guard and builds; an array in a list given by value is guarded
#       in the caller's buffer.
#   borrow_accept/for_round_drop_parts.iron   what such a round goes on
#       doing: another element replaced, the element replaced after the
#       last read of the variable, a part without a `drop` block changed,
#       a round left early.
#   borrow_for_element_gaps/*.iron   what the rule does not follow (a
#       view kept in a `var`, a view bound to a `val` or a slice, an
#       element that holds an interface value or is an enum whose
#       payload has a `drop` block, #2326; an element that holds a
#       StringBuilder changed by a function value read out of a field,
#       #2344):
#       accepted with strict. Those named in `kept_gaps` run clean,
#       because the round keeps the element; those named in
#       `guarded_gaps` are stopped by the guard of the round before the
#       `drop` block runs (#2382); the others read freed memory. When
#       one comes to be rejected this fails: move the fixture to
#       compile_fail/borrow.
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
stopped=0
unkept=0
guarded=0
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
    case "${name}" in
        # A builder that is given another value under the round that reads
        # it has a `drop` block: the guard of the round (#2382).
        for_element_builder_replaced|for_element_by_builder_replaced|\
        for_element_by_builder_interface_replaced)
            expect=guarded ;;
        for_element_bounded|for_element_bounded_clear|for_element_by_bounded_callee|\
        for_element_by_fixed_callee|for_element_fixed_array|for_element_fixed_array_replaced|\
        for_element_by_interface_fixed|for_element_by_bounded_global_loop|\
        for_element_by_bounded_method_loop_lambda|for_element_by_fixed_global_loop|\
        for_element_by_fixed_global_loop_relay|for_element_by_fixed_method_loop|\
        for_element_by_interface_bounded_*|for_element_by_interface_array_*|\
        for_element_by_interface_fixed_next_round|for_element_by_function_value_bounded_drained|\
        for_element_builder*|for_element_by_builder_*)
            expect=fails ;;
        for_element_by_method_grows|for_element_by_view_inner_list|for_element_field|\
        for_element_inner_clear|for_element_inner_map|for_element_inner_push|for_element_object|\
        for_element_by_interface_inner_list|for_element_shared_field_inner_list|\
        for_element_by_view_grows)
            expect=stops ;;
        *)
            expect=clean ;;
    esac
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
        "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    invalid=0
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" && invalid=1
    case "${expect}" in
        clean)
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "the round keeps the element, and a memory error, a leak or a failure at run time (exit ${rc}): ${f}"; }
            kept=$((kept + 1)) ;;
        stops)
            [ "${invalid}" -eq 0 ] && [ "${rc}" -eq 134 ] &&
                grep -qE 'list changed while a pointer to one of its elements is in use|index out of bounds' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "expected to stop at the pin with no invalid read (exit ${rc}): ${f}"; }
            stopped=$((stopped + 1)) ;;
        guarded)
            [ "${invalid}" -eq 0 ] && [ "${rc}" -eq 134 ] &&
                grep -q 'an element that a for loop is reading was released' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "expected the guard of the round to stop it with no invalid read (exit ${rc}): ${f}"; }
            guarded=$((guarded + 1)) ;;
        fails)
            [ "${invalid}" -eq 1 ] ||
                { cat "${work}/${name}.vg"; fail "listed as not kept, and no invalid read (exit ${rc}): take it off the list: ${f}"; }
            unkept=$((unkept + 1)) ;;
    esac
done
[ "${always}" -ge 33 ] || fail "only ${always} fixtures that are errors on every build"
[ "${called}" -ge 76 ] || fail "only ${called} fixtures of a change made by a callee"
[ "${kept}" -ge 58 ] || fail "only ${kept} fixtures whose element the round keeps"
[ "${stopped}" -eq 10 ] || fail "${stopped} fixtures stopped at the pin, expected 10"
[ "${unkept}" -eq 38 ] || fail "${unkept} fixtures not kept, expected 38"
[ "${guarded}" -eq 3 ] || fail "${guarded} fixtures stopped by the guard of a round, expected 3"

for near in for_element_near_misses for_view_near_misses for_route_near_misses \
            for_route_callee_near_misses for_fixed_callee_loop_near_misses \
            for_unpinned_near_misses for_round_keep function_value_field_list \
            for_round_ends_early builder_near_misses builder_lent_near_misses \
            for_round_drop_parts for_loop_guard_near_misses \
            for_loop_guard_exact for_loop_guard_parked \
            for_loop_guard_value_parameter; do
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

stops=0
for f in "${TESTS}"/integration/borrow_for_element_stops/*.iron; do
    [ -e "${f}" ] || continue
    name="stop_$(basename "${f}" .iron)"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        # A fixture that says so is for the default build: the checker has
        # a rule for it.
        [ -n "${mode}" ] && grep -q '^-- Default build only' "${f}" && continue
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 134 ] && ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
            grep -q 'list changed while a pointer to one of its elements is in use' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "expected the pin's panic and no invalid read (${flavor:-default}, exit ${rc}): ${f}"; }
    done
    stops=$((stops + 1))
done
[ "${stops}" -ge 1 ] || fail "no fixture in borrow_for_element_stops"

# An object with a `drop` block in the element: the guard of the round.
drops=0
for f in "${TESTS}"/integration/borrow_for_element_drops/*.iron; do
    [ -e "${f}" ] || continue
    name="drop_$(basename "${f}" .iron)"
    message="$(sed -n 's/^-- Panic: //p' "${f}")"
    [ -n "${message}" ] || message='an element that a for loop is reading was released'
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        [ -n "${mode}" ] && grep -q '^-- Default build only' "${f}" && continue
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 134 ] && ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
            grep -qF "${message}" "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "expected the round's guard to stop it with no invalid read (${flavor:-default}, exit ${rc}): ${f}"; }
        grep -qx 'before' "${work}/${name}.out" ||
            { cat "${work}/${name}.out"; fail "stopped before the round that makes the change (${flavor:-default}): ${f}"; }
        sed -n '/^before$/,$p' "${work}/${name}.out" | grep -q '^drop' &&
            { cat "${work}/${name}.out"; fail "a drop block ran under the round (${flavor:-default}): ${f}"; }
    done
    drops=$((drops + 1))
done
[ "${drops}" -ge 30 ] || fail "only ${drops} fixtures in borrow_for_element_drops"

# The gaps of the checker whose program the round's keep makes run clean.
kept_gaps=" view_var "
# Those the guard of the round stops (#2382).
guarded_gaps=" function_value_enum_block_payload "
gaps_guarded=0
gaps=0
gaps_kept=0
for f in "${TESTS}"/integration/borrow_for_element_gaps/*.iron; do
    [ -e "${f}" ] || continue
    base="$(basename "${f}" .iron)"
    name="gap_${base}"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" ||
        { echo "${out}"; fail "a known gap is closed, move the fixture to compile_fail/borrow: ${f}"; }
    (cd "${work}" && "${IRONC}" build "${f}" --borrow-check=strict -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    if [[ "${kept_gaps}" == *" ${base} "* ]]; then
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "the round keeps the element of this gap, and a memory error, a leak or a failure at run time (exit ${rc}): ${f}"; }
        gaps_kept=$((gaps_kept + 1))
    elif [[ "${guarded_gaps}" == *" ${base} "* ]]; then
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 134 ] && ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
            grep -q 'an element that a for loop is reading was released' "${work}/${name}.vg" &&
            ! grep -q '^drop' "${work}/${name}.out" ||
            { cat "${work}/${name}.vg"; fail "the guard of the round stops this gap before a drop block runs, and it did not (exit ${rc}): ${f}"; }
        gaps_guarded=$((gaps_guarded + 1))
    else
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "a known gap no longer fails at run time: add it to kept_gaps: ${f}"; }
    fi
    gaps=$((gaps + 1))
done

echo "borrow_for_element_memcheck OK (${always} errors on every build, ${called} with the checker; ${kept} kept for the round, ${stopped} stopped at the pin, ${guarded} by the guard of a round, ${unkept} not kept; near misses and the kept loops clean, ${stops} stopped by a pin, ${drops} by the guard of a round, ${gaps} known gaps of which ${gaps_kept} kept and ${gaps_guarded} stopped by the guard)"
