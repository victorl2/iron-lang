#!/usr/bin/env bash
# A view read after a function changed what it is a view of (#2228), under
# valgrind:
#   compile_fail/borrow/view_read_by_*.iron   carry //iron:borrow and are
#       rejected (E0377 and nothing else) as they are written, with
#       --borrow-check=on and with strict. Without the hint the default
#       mode accepts each, or rejects it with E0377 alone when the view is
#       of a global, of a part of one or of a local that a closure shares
#       (#2840: an error of every build); --no-borrow-check builds each,
#       and built so every one reads or writes freed memory: the view
#       points into a buffer that the list left, into text that was given back, or past the end of a bounded
#       vector, into the buffer a StringBuilder left (view_read_by_builder_*,
#       #2344). The rejection stands for a real failure. A view pins
#       nothing and retains nothing, so if code generation comes to keep
#       the source of a view this fails and the rule can be relaxed.
#       view_read_by_handle_repointed_* are rejected in the same way and run
#       clean: the compiled code keeps the `shared` handle a view operand
#       was read through until the operation is done (#2982).
#   compile_fail/borrow/self_capture_*.iron   the same clash in a closure that
#       captures `self` and may outlive the method: E0271 on every build
#       (#2594) beside the E0377, in the three modes. No build makes the
#       program, so nothing is run.
#   compile_fail/view_global_*.iron, view_shared_local_*.iron   the same
#       rule on every build (#2840): no hint, E0377 and nothing else in the
#       three modes, and an invalid read when --no-borrow-check builds it.
#   compile_fail/view_behind_handle_*.iron   the same for a view of what
#       lies behind a `shared` handle (#2963).
#   Of all of these, those whose change is made by a function value the code
#       does not show, or in a function that such a value may run, stop at
#       the change instead: what the view reads is pinned while the function
#       value runs (#2963, view_value_pins/matrix.py). They are counted
#       apart as well, and none reads freed memory first.
#   compile_fail/view_element_held_*.iron   the same for a view of
#       anything, a local, a parameter or a field among them, when the
#       change runs under a pointer to an element reached through the view
#       that a call holds (#2821): a later argument, the callee, the
#       caller that gives one object for the view and for the change, a
#       method of the library that reads an array where it lies.
#   compile_fail/view_element_held_array_*.iron   the same when the change runs
#       in the index or a bound of a subscript of an array inside such an
#       element (#2999).
#   compile_fail/view_lent_*.iron   the same for a view of something in a
#       list of a value the function was given by value (#2966).
#   compile_fail/view_payload_*.iron   the same for a view of the payload of
#       a `match` that is kept past the arm (#3089).
#   compile_fail/view_given_twice_*.iron   the same for a call that gives
#       one place, as it is written, for the name the function has the view
#       under and for the one it makes the change under (#3001).
#   borrow_accept/view_read_near_misses.iron, view_route_near_misses.iron,
#   view_handle_near_misses.iron, view_handle_other_places.iron
#       accepted in the three modes; each prints its expected output and
#       runs without a memory error or a leak, in a debug and in a release
#       build. The second holds the near misses of the routes of #2376: a
#       method called through an interface, a function value read out of
#       storage, a function given beside the view. The third those of a
#       view behind a `shared` handle that has no name (#2646): a handle
#       that was never given away, an object that is not `shared`, another
#       list, another type, two handles bound to two objects.
#   borrow_accept/view_later_closure_near_misses.iron   the same for a
#       closure that outlives the function that wrote it (#2667).
#   borrow_accept/view_given_closure_near_misses.iron   the same for a
#       closure given to a function value that runs it (#2698), whose
#       breaks are compile_fail/borrow/view_read_by_given_closure_*.
#   borrow_accept/view_var_element_near_misses.iron   the same for a view
#       of a part of an element of a `var` view that has no one name
#       (#2721; the breaks are view_read_by_var_view_*).
#   compile_fail/borrow/view_of_loop_variable_var_view_*.iron   a view of a
#       list of the variable of a loop that reads an element of such a
#       `var` view (#2721): rejected in the three modes as the others are.
#       The variable is kept for the round (#2287), so without the hint
#       the program stops at the pin of the round and reads no freed
#       memory.
#   borrow_accept/view_global_call_near_misses.iron   the same for a view
#       of a global read after a call of a function that does not change
#       what it reads (#2840).
#   borrow_accept/view_lent_near_misses.iron   the same for a view of a
#       part of a value given by value (#2966).
#   borrow_accept/view_call_element_near_misses.iron   the same for an
#       element reached through a view that a call borrows (#2747), whose
#       breaks are compile_fail/borrow/view_read_by_call_element_*.
#   compile_fail/borrow/view_param_lent_*.iron   a value lent out of an
#       element of a view parameter while the function that lends it
#       makes a change, or runs a function it is given (#2734): E0377 in
#       the three modes, at the call that gives the view. Without the hint
#       each builds and stops at a pin or runs clean: the value is kept
#       (the ones that lend an interface value read freed memory until
#       #2999).
#       borrow_accept/view_param_lent_near_misses.iron holds the near
#       misses, borrow_accept/view_param_lent_calls_apart.iron the views
#       that two calls of a function value give, which are not compared
#       with each other.
#       In view_param_lent_giver_* the function that gives the views is
#       itself given as a value, and a third runs the one with the other
#       (#2991); its near misses are
#       borrow_accept/view_param_lent_giver_near_misses.iron and
#       view_param_lent_giver_many_levels.iron.
#   compile_fail/borrow/view_element_pointer_kept_*.iron   a pointer to an
#       element reached through a view, kept after the call it was lent
#       to (#2747): E0376 in the three modes; without the hint the program
#       stops at the read (`stale pointer dereference`), as by the name of
#       the list (#2998).
#   borrow_accept/view_given_near_misses.iron   the same for a function
#       value that is given a function (#2570): the function behind it may
#       hold a view while it runs what it is given.
#   borrow_accept/view_given_change_near_misses.iron   the same for a
#       function that is given beside a view and writes through its view
#       parameter while it holds a view of its own (#3185), whose breaks are
#       compile_fail/borrow/view_read_by_given_view_*.
#   borrow_accept/view_beside_near_misses.iron   the same for a function
#       value that is given a `shared` handle beside a function (#2645): the
#       function behind it may hold a view of what lies behind the handle.
#   borrow_accept/view_places_near_misses.iron   the same for a function
#       that is given to a function parameter and called there with handles
#       or a view (#2666): it may hold a view behind one while it changes
#       what lies behind another.
#   borrow_accept/view_places_kept_near_misses.iron   the same for such a
#       function where it is not kept (#2666): called by name, through a
#       local `val`, given to a parameter that does not keep it; and
#       functions without such a clash kept.
#   borrow_accept/view_lambda_places_near_misses.iron   the same for a
#       lambda that is run with places and read with them in the place of
#       its parameters (#2677, view_read_by_lambda_given_places_*).
#   borrow_accept/view_closure_near_misses.iron   the same for a closure
#       that is given to a function parameter and calls another function
#       parameter with a handle, and for a closure handed on inside a
#       closure that a holder runs (#2697).
#   borrow_accept/view_unnamed_route_near_misses.iron   the same for a
#       change reached through a handle without a name (a field, the result
#       of a call), a lambda given to a helper, a holder that is kept and a
#       view of a local a closure captured (#2909, #2910, #2911).
#   borrow_accept/view_handle_origin_near_misses.iron   the same for a
#       second handle whose origin is the result of a call, a `var` that
#       was assigned, a tuple pattern or the parameter of a lambda (#2665).
#   borrow_accept/view_handle_repointed_near_misses.iron   the same for a
#       view written as an operand whose handle is pointed elsewhere while
#       the view is in use (#2674, view_read_by_handle_repointed_*): another
#       place is changed, or a `val`, a receiver or a temporary keeps the
#       object.
#   borrow_view_read_gaps/*.iron   what the rule does not follow: accepted
#       with strict, and the program reads freed memory. When one comes to
#       be rejected this fails: move the fixture to compile_fail/borrow.
# Usage: borrow_view_read_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
ulimit -c 0
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_view_read_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

# Did the program NAME stop at the pin of a view (#2963), with nothing
# freed read before?
stopped_view() {
    [ "$2" -eq 134 ] &&
        grep -qE '(iron|  cause): value changed while a view of it is in use' "${work}/$1.vg" &&
        ! grep -qE 'Invalid (read|write)' "${work}/$1.vg"
}

stopped_pin=0
called=0
every=0
stopped_kept=0
kept_round=0
stopped_builder=0
held_builder=0
left_slot=0
kept_handle=0
for f in "${TESTS}"/compile_fail/borrow/view_read_by_*.iron; do
    name="$(basename "${f}" .iron)"
    grep -q '^ *//iron:borrow' "${f}" || fail "a change made by a callee needs the hint: ${f}"
    # The pointer this one reads was lent to a call that is over, and the
    # summary of the function that gave it back says so (#4122): E0376 too.
    expected='E0377'
    [ "${name}" = view_read_by_call_element_result_lambda ] && expected='E0377\|E0376'
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
        [ "${expected}" = E0377 ] || grep -q 'error\[E0376\]' <<< "${out}" ||
            { echo "${out}"; fail "no E0376 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v "${expected}")" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    if ! (cd "${work}" && "${IRONC}" check "${name}.iron" > "${name}.log" 2>&1); then
        # An error of every build (#2840): E0377 and nothing else.
        grep -q 'error\[E0377\]' "${work}/${name}.log" &&
            [ -z "$(grep -o 'error\[E[0-9]*\]' "${work}/${name}.log" | grep -v "${expected}")" ] ||
            { cat "${work}/${name}.log"; fail "rejected without the checker without the hint, not by E0377 alone: ${f}"; }
        every=$((every + 1))
    fi
    (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    case "${name}" in
        # What is read is a pointer to an element that a function gave
        # back: it ended with the call that was lent it (#2998), so the
        # read stops the program.
        view_read_by_call_element_result_lambda)
            [ "${rc}" -eq 134 ] && grep -q 'stale pointer dereference' "${work}/${name}.vg" &&
                ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "a pointer kept past its call did not stop (exit ${rc}): ${f}"; }
            stopped_kept=$((stopped_kept + 1))
            continue ;;
        # The view is read by a loop, and the function value replaces the
        # elements and leaves the list where it is: the round of a loop
        # over a view keeps an element that holds an interface value
        # (#2759), so this one runs clean. The rule rejects it for what
        # the function value may do to the list.
        view_read_by_function_value_loop_slice)
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "the round keeps the element, and a failure at run time (exit ${rc}): ${f}"; }
            kept_round=$((kept_round + 1))
            continue ;;
        # A value that holds a builder and is lent as the bytes it had at
        # the call (#2420): the push through the global stops the program
        # before the builder moves its buffer, where it read freed memory.
        # A builder that is lent itself is held by the view the callee made
        # of its bytes (#3091): the push stops at the builder.
        # A bounded vector popped under the view: the slot it gave up owns
        # nothing (#2772), so the view reads an empty string there and no
        # freed memory. The rule rejects it for the element that left.
        view_read_by_bounded)
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "the slot of an element that left owns nothing, and a failure at run time (exit ${rc}): ${f}"; }
            left_slot=$((left_slot + 1))
            continue ;;
        # The view was read through a `shared` handle whose place is given
        # another handle: the compiled code keeps the handle for the
        # operation (#2982), so the object is read while it lives.
        view_read_by_handle_repointed_*)
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "the handle the view was read through is kept for the operation, and a failure at run time (exit ${rc}): ${f}"; }
            kept_handle=$((kept_handle + 1))
            continue ;;
        view_read_by_builder_*)
            if [ "${rc}" -eq 134 ] && grep -q 'an object that is in use was changed' "${work}/${name}.vg"; then
                grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
                    { cat "${work}/${name}.vg"; fail "stopped after the freed buffer was read: ${f}"; }
                stopped_builder=$((stopped_builder + 1))
                continue
            fi
            if [ "${rc}" -eq 134 ] && grep -q 'StringBuilder changed while' "${work}/${name}.vg"; then
                grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
                    { cat "${work}/${name}.vg"; fail "stopped after the freed buffer was read: ${f}"; }
                held_builder=$((held_builder + 1))
                continue
            fi ;;
    esac
    if stopped_view "${name}" "${rc}"; then
        stopped_pin=$((stopped_pin + 1))
        called=$((called + 1))
        continue
    fi
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "no failure at run time (exit ${rc}): ${f}"; }
    called=$((called + 1))
done
[ "${stopped_kept}" -eq 1 ] || fail "${stopped_kept} fixtures stopped at a pointer kept past its call, expected 1"
[ "${kept_round}" -eq 1 ] || fail "${kept_round} fixtures kept by the round of a loop over a view, expected 1"
[ "${left_slot}" -eq 1 ] || fail "${left_slot} fixtures that read the slot of an element that left, expected 1"
[ "${stopped_builder}" -eq 5 ] || fail "${stopped_builder} fixtures stopped at the push to a lent builder, expected 5"
[ "${held_builder}" -eq 2 ] || fail "${held_builder} fixtures stopped at a builder that a view of its bytes holds, expected 2"
[ "${kept_handle}" -ge 39 ] || fail "${kept_handle} fixtures kept by the handle of the view, expected 39 or more"
[ "${called}" -ge 490 ] || fail "only ${called} fixtures of a view read after a call"
[ "${every}" -ge 1 ] || fail "no fixture of a view read after a call is an error of every build (#2840)"

# The closure that makes or meets the change captures `self` and may outlive
# the method: E0271, which --no-borrow-check does not waive (#2594), and the
# E0377 of the clash beside it.
self_captured=0
for f in "${TESTS}"/compile_fail/borrow/self_capture_*.iron; do
    grep -q '^ *//iron:borrow' "${f}" || fail "a change made by a callee needs the hint: ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        codes="$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | sort -u | paste -sd' ' -)"
        [ "${codes}" = "error[E0271] error[E0377]" ] ||
            { echo "${out}"; fail "expected E0271 and E0377 (${mode:-default}): ${f}"; }
    done
    out="$("${IRONC}" check --no-borrow-check "${f}" 2>&1)" && fail "accepted with the checker off: ${f}"
    grep -q 'error\[E0271\]' <<< "${out}" || { echo "${out}"; fail "no E0271 with the checker off: ${f}"; }
    self_captured=$((self_captured + 1))
done
[ "${self_captured}" -eq 2 ] || fail "${self_captured} fixtures of a captured self, expected 2"

# The same rule on every build (#2840): a view of a global, of a part of
# one or of a local that a closure shares, read after code that is called
# changed its source. No hint: E0377 alone in the three modes, and an
# invalid read when the rule is waived. And the change that runs while a
# call holds a pointer to an element reached through a view of anything
# (#2821).
global=0
for f in "${TESTS}"/compile_fail/view_global_*.iron "${TESTS}"/compile_fail/view_shared_local_*.iron \
         "${TESTS}"/compile_fail/view_given_twice_*.iron \
         "${TESTS}"/compile_fail/view_element_held_*.iron "${TESTS}"/compile_fail/view_lent_*.iron \
         "${TESTS}"/compile_fail/view_payload_*.iron; do
    name="$(basename "${f}" .iron)"
    grep -q '^ *//iron:borrow' "${f}" && fail "an error of every build carries no hint: ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) &&
        fail "a build without the checker builds it: ${f}"
    (cd "${work}" && "${IRONC}" build --no-borrow-check "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with --no-borrow-check: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    if stopped_view "${name}" "${rc}"; then
        global=$((global + 1))
        continue
    fi
    # (A write into an element that a running call reads in an object it was
    # given stops the program, #2876: a failure too, for the view_lent_* ones.)
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { [[ "${name}" == view_lent_* ]] && [ "${rc}" -ne 0 ] &&
            grep -q 'a value that is in use was changed' "${work}/${name}.vg"; } ||
        { cat "${work}/${name}.vg"; fail "no failure at run time (exit ${rc}): ${f}"; }
    global=$((global + 1))
done
[ "${global}" -ge 30 ] || fail "only ${global} fixtures of a view rejected on every build"

# A view of what lies behind a `shared` handle is held on every build too,
# and what the rule waived does is an invalid read, or the stop at the pin
# where a function value makes the change (#2963).
behind=0
for f in "${TESTS}"/compile_fail/view_behind_handle_*.iron; do
    name="$(basename "${f}" .iron)"
    grep -q '^ *//iron:borrow' "${f}" && fail "an error of every build carries no hint: ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        [ "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | sort -u)" = "error[E0377]" ] ||
            { echo "${out}"; fail "not E0377 alone (${mode:-default}): ${f}"; }
    done
    "${IRONC}" build --no-borrow-check "${f}" -o "${work}/${name}.bin" > "${work}/${name}.log" 2>&1 ||
        { cat "${work}/${name}.log"; fail "does not build with --no-borrow-check: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    stopped_view "${name}" "${rc}" || grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "no failure at run time (exit ${rc}): ${f}"; }
    behind=$((behind + 1))
done
[ "${behind}" -ge 7 ] || fail "only ${behind} fixtures of a view behind a handle, expected 7 or more"
[ "${stopped_pin}" -ge 417 ] || fail "only ${stopped_pin} fixtures stopped at the pin of a view, expected 417 or more"

# A pointer to an element reached through a view that is kept after the
# call it was lent to returned (#2747): E0376 in the three modes, as for
# the element of the list by its name, and without the checker the program
# stops at the read, as by the name (#2998; it read freed memory). (Where the call that is given the result changes the list itself
# the hold of that call reports E0377 beside it.)
lent=0
for f in "${TESTS}"/compile_fail/borrow/view_element_pointer_kept_*.iron; do
    name="$(basename "${f}" .iron)"
    grep -q '^ *//iron:borrow' "${f}" || fail "the rule of the lent pointer needs the hint: ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0376\]' <<< "${out}" || { echo "${out}"; fail "no E0376 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v -e E0376 -e E0377)" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    [ "${rc}" -eq 134 ] && grep -q 'stale pointer dereference' "${work}/${name}.vg" &&
        ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "the pointer did not stop at the read (exit ${rc}): ${f}"; }
    lent=$((lent + 1))
done
[ "${lent}" -ge 12 ] || fail "only ${lent} fixtures of a kept pointer to an element of a view"

param_lent=0
for f in "${TESTS}"/compile_fail/borrow/view_param_lent_*.iron; do
    name="$(basename "${f}" .iron)"
    grep -q '^ *//iron:borrow' "${f}" || fail "a change made by a callee needs the hint: ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
        { cat "${work}/${name}.vg"; fail "the value lent out of the view is not kept for the call: ${f}"; }
    param_lent=$((param_lent + 1))
done
[ "${param_lent}" -ge 82 ] || fail "only ${param_lent} fixtures of a value lent out of a view parameter"

kept=0
for f in "${TESTS}"/compile_fail/borrow/view_of_loop_variable_var_view_*.iron; do
    name="$(basename "${f}" .iron)"
    grep -q '^ *//iron:borrow' "${f}" || fail "a change made by a callee needs the hint: ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    if grep -qE 'Invalid (read|write)' "${work}/${name}.vg"; then
        cat "${work}/${name}.vg"
        fail "the variable of the loop is not kept for the round, move the fixture to view_read_by_*: ${f}"
    fi
    grep -q 'list changed while a pointer to one of its elements is in use' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "expected the pin's panic (exit ${rc}): ${f}"; }
    kept=$((kept + 1))
done
[ "${kept}" -ge 10 ] || fail "only ${kept} fixtures of a view of a kept loop variable"

for f in "${TESTS}/integration/borrow_accept/view_read_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_route_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_handle_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_handle_other_places.iron" \
         "${TESTS}/integration/borrow_accept/view_var_element_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_later_closure_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_reordered_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_left_in_variable_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_bounded_shorter_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_given_closure_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_call_element_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_param_lent_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_param_lent_calls_apart.iron" \
         "${TESTS}/integration/borrow_accept/view_param_lent_giver_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_param_lent_giver_many_levels.iron" \
         "${TESTS}/integration/borrow_accept/view_param_lent_lambda_hands_view_on.iron" \
         "${TESTS}/integration/borrow_accept/view_given_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_given_change_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_beside_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_places_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_places_kept_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_lambda_places_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_closure_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_handle_origin_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_global_call_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_lent_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_handle_repointed_near_misses.iron" \
         "${TESTS}/integration/borrow_accept/view_unnamed_route_near_misses.iron"; do
[ -f "${f}" ] || fail "missing fixture: ${f}"
for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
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

# What #2840 leaves with the checker because a build without the checker runs it
# right: a view of a part of the variable of a loop over a global, read in
# the round (the round keeps it), and a view of a `val` under a function
# value out of storage. The marked calls are E0377 with the checker on
# and with strict, a check with the checker off accepts the program, and it runs clean
# in two builds.
# view_behind_handle_unknown.iron: the same for a view behind a `shared`
# handle under a function value that changes something else (#2963).
# view_element_held_near_misses.iron: the same for what #2821 leaves with
# the checker (a receiver that is read out of a copy), beside the near
# misses every mode accepts.
# view_element_lent_near_misses.iron: the same for an element that is given
# to a call through a view while a function value changes something else, or
# the element where it sits (#3214).
for f in "${TESTS}/integration/view_global_rounds.iron" \
         "${TESTS}/integration/view_behind_handle_unknown.iron" \
         "${TESTS}/integration/view_element_held_near_misses.iron" \
         "${TESTS}/integration/view_element_lent_near_misses.iron"; do
[ -f "${f}" ] || fail "missing fixture: ${f}"
want="$(grep -n '// E0377' "${f}" | cut -d: -f1 | paste -sd' ' -)"
[ -n "${want}" ] || fail "no marked line: ${f}"
out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected by a check with the checker off: ${f}"; }
for mode in "--borrow-check=on" "--borrow-check=strict"; do
    out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
    [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
        { echo "${out}"; fail "another error (${mode}): ${f}"; }
    got="$(grep -A1 '^error\[E0377\]' <<< "${out}" | grep -oE 'iron:[0-9]+:' | cut -d: -f2 | sort -un | paste -sd' ' -)"
    [ "${got}" = "${want}" ] || { echo "${out}"; fail "E0377 at lines [${got}], expected [${want}] (${mode}): ${f}"; }
done
for flavor in "" "--release"; do
    (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o rounds.bin > rounds.log 2>&1) ||
        { cat "${work}/rounds.log"; fail "does not build (${flavor:-default}): ${f}"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/rounds.bin" > "${work}/rounds.out" 2> "${work}/rounds.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/rounds.vg" ] ||
        { cat "${work}/rounds.vg"; fail "memory error, leak or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
    cmp -s "${work}/rounds.out" "${f%.iron}.expected" ||
        { diff "${work}/rounds.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
done
done

gaps=0
for f in "${TESTS}"/integration/borrow_view_read_gaps/*.iron; do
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

echo "borrow_view_read_memcheck OK (${called} rejected with the checker and wrong at run time, ${stopped_pin} of them stopped at the pin of a view, ${every} of them on every build, ${behind} behind a handle, ${global} more rejected on every build and wrong at run time, ${lent} kept pointers rejected and wrong at run time, ${kept} rejected and stopped at the pin of the round, near misses clean, ${gaps} known gaps)"
