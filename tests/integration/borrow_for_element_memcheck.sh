#!/usr/bin/env bash
# An element changed under the `for` loop that reads it (#1538), under
# valgrind:
#   compile_fail/borrow/for_element_*.iron   each is rejected (E0377) with
#       --borrow-check=on and with strict, and without the checker as it is
#       written. What the same program does when it is built without the
#       rule:
#     for_element_by_*   carry //iron:borrow: the change is made by
#       something the body of the loop calls (a function, a method, a
#       closure a callee runs, a `drop` block, the callee's own loop).
#       Without the hint the unchecked mode accepts them, or rejects them
#       with E0377 alone where the loop is over a view of a global that
#       what the call runs changes (#2840).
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
#       fails   not kept, and valgrind reports an invalid read.
#       left    a function value pops an element under a loop over a view
#               of the list: what the view reads is pinned while the value
#               runs, and the program stops (#2963). No invalid read.
#     A loop over an array of fixed size or a bounded vector reads out of
#     a copy of the array, and that copy owns what it copied wherever the
#     loop may run code that replaces an element (#2136): those fixtures
#     run clean, and one stops where its second round pops from the vector
#     its first round emptied. One still fails: a local array assigned by
#     the body of its own loop, which only --no-borrow-check builds.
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
#     for_element_by_view_slice_grows and _slice_arm are the same for a
#     slice of such a view made in the loop header, which is the loop over
#     the list from the one bound to the other (#2357): the first stops at
#     the pin, the second runs clean, its arm holding the payload.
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
#     for_element_by_optional_array_param_* (#2756): the same loop over
#     an optional array of fixed size or bounded vector that is a `var`
#     parameter, under the check that narrows it; the caller's argument is
#     the optional, which was not taken for an array. The loop owns its
#     copy: all ten run clean.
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
#     Built without the rule, all nine read freed memory until the loop
#     kept what its copy names (#2136).
#     for_element_builder* and for_element_by_builder_* (#2344): the
#     element holds a `StringBuilder`, or is one, that is added to,
#     finished or given another value under the loop, by the body of the
#     loop, a function, a method, a closure, a `drop` block, a method
#     called through an interface or a function value, or by a function
#     the list was lent to under another name. A builder is three
#     numbers and is never copied: the variable goes on with the address
#     of the buffer the builder had, so the round pins that buffer, and
#     what moves it or gives it away stops the program (#2539).
#     Built without the rule, eighteen stop at that pin with
#     `StringBuilder changed while a for loop is reading the element it
#     is in` (one of them over a view made in the header of the loop,
#     #2376; _drop_block as the panic of a `drop` block, which is where
#     its builder grows); the three whose builder is given another value
#     are stopped by the guard of the round, a builder having a `drop`
#     block (#2382). Until #2539 the eighteen read freed memory.
#     for_element_by_builder_interface_inner_loop, _builder_interface_self,
#     for_element_by_interface_other_name and _function_given_list_loop
#     (#2856): the change is made through an interface under the inner loop
#     of a nest, or reaches the list the loop is over by another name than
#     the function that loops has for it. Built without the rule, the two
#     with a builder stop at its pin and the round keeps the String.
#     for_element_by_method_loop_handed_*, _method_relay_*,
#     _method_view_param_loop, _function_relay_method_view,
#     _static_method_relay_view, _interface_view_param_loop*,
#     _view_slice_relay, _init_*loop, _wrapped_lambda_*, _var_param_*,
#     _shared_list_relay and _view_param_past_64 (#2372): the function
#     value reaches the loop that runs it through a method of the receiver
#     or of a field, a static method, an interface method or an `init`, or
#     inside a lambda the function that loops is given; the loop hands it
#     to a method or an `init` that calls it; the loop is over a list of a
#     `var` parameter, a `shared` list handed on, or a parameter after the
#     64th. Built without the rule,
#     the round keeps the element in nineteen, _method_relay_receiver_pop
#     stops at the pin of the loop, and _interface_view_param_loop_pop
#     at the pin of the view it is over (#2963).
#     for_element_by_callee_loop_under_view_* (#2607): the loop that runs
#     the function value is under an element of a view parameter: over an
#     array, a bounded vector or a list of that element, over a view of
#     it, through a slice, a `ViewMut`, a method of the element, the
#     variable of a loop over the parameter, or handed on as a view of the
#     part. Built without the rule the round keeps the element in twelve,
#     and _list_pop and _method stop at the pin of the loop.
#     for_element_by_interface_view_bounded, _view_fixed_val, _view_val_list,
#     _view_slice_inner, _view_call_result, _view_val_of_loop_variable and
#     for_element_by_function_value_view_fixed_builder (#2414): a loop over
#     a view that is not the loop over a list (of a bounded vector or an
#     array of fixed size, a view bound to a `val`, also in a round of an
#     outer loop, a slice, the result of a call), whose element holds an
#     interface value or a builder, changed by a method called through an
#     interface or a function value read out of a field. Built without the
#     rule, the five whose element holds an interface value and whose
#     round reads the element (_view_bounded, _view_fixed_val,
#     _view_val_list, _view_call_result, _view_val_of_loop_variable) run
#     clean: the round of a loop over a view keeps what the element owns
#     and holds the places of its interface values where the view has
#     them (#2759). _view_slice_inner (a slice of a view of a bounded
#     vector in an element, whose rows hold a builder) and the builder
#     stop at the pin of the builder's buffer (#2539).
#     for_element_by_callee_loop_immediate_lambda (#2658): the function
#     value is called inside a lambda that is called where it is written,
#     in a loop over a view parameter. Built without the rule it stops at
#     the pin of the view when the list is popped under it (#2963).
#     for_element_by_interface_view_mut_* and
#     for_element_by_function_value_view_mut_* (#2725): a writable view of
#     what the loop is over is given to a method called through an
#     interface or to a function value, by the loop or by a function it
#     calls, which may make the view itself. Built without the rule,
#     _interface_view_mut_inner_push and _var_param stop at the pin of
#     the list inside the element and the others are kept:
#     _interface_view_mut_given, whose elements hold an interface value in
#     an array of fixed size, since the loop holds their places (#2136).
#     for_element_by_fixed_view_* (#2749): an array of fixed size or a
#     bounded vector inside an element, written through a writable view of
#     it by a function the body calls, by one that was given the view or a
#     slice of it, by a method of the element, by a function the element
#     was given to as a `var` parameter, two levels down, under a loop
#     over a view of the outer array. Built without the rule, six run
#     clean (the round or the copy of the loop keeps the Strings and holds
#     the place of the interface value, #2136) and so does _over_view:
#     the round of a loop over a view keeps an interface value (#2759).
#   borrow_accept/view_mut_given_near_misses.iron   the same routes where
#       nothing the loop reads can be released (#2725).
#     for_element_by_interface_in_view_param_loop* (#2726): the function
#     loops over a view it is given and changes what the view is of through
#     a method called through an interface (a parameter, a local, reached
#     through a function it calls), with the variable read after the call
#     or lent to it; the view handed on, the walker called through an
#     interface, the loop left after the read. _function_given,
#     _lambda_given: the change is made through an interface by a function
#     the walker is given beside the view; _function_relayed: given to the
#     function that makes the view, which hands it on;
#     _function_given_var_list: the view is of a list that function was
#     given as a `var` parameter. _run_lambda: by a lambda that a call in
#     the loop runs. _view_of_part: the inner loop is over a view of an
#     array in the variable of the outer loop, read before the call.
#     for_element_by_view_param_var_fixed: the view given is a `var` that
#     was assigned and may be a view of an array of fixed size. The
#     element holds an interface value, which the round of a loop over a
#     view keeps (#2759): built without the rule, all thirteen run clean.
#     for_element_by_interface_under_view_param_inner_list: the loop is
#     over the list in each element of the view, which is pinned, and the
#     round keeps the element: it runs clean.
#     for_element_by_interface_under_view_param_fixed_array,
#     for_element_by_interface_function_given_bounded_loop,
#     _bounded_var_loop, for_element_by_interface_receiver_bounded_loop:
#     the loop is over an array of fixed size or a bounded vector that is
#     not a view (in an element of the view, by its name, a `var`
#     parameter, of the receiver). It reads the copy it took when it
#     started, which keeps what it copied (#2136): these run clean and
#     print the elements as they were, which is what the rule refuses.
#   borrow_accept/for_element_near_misses.iron, for_view_near_misses.iron,
#   for_route_near_misses.iron, for_route_callee_near_misses.iron,
#   for_fixed_callee_loop_near_misses.iron, for_optional_array_param_near_misses.iron,
#   for_unpinned_near_misses.iron,
#   for_view_route_near_misses.iron,
#   builder_near_misses.iron, builder_lent_near_misses.iron,
#   for_callee_chain_near_misses.iron, for_view_param_route_near_misses.iron,
#   for_view_element_route_near_misses.iron,
#   for_fixed_view_near_misses.iron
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
#   borrow_accept/for_round_builder.iron   what goes on running with a
#       builder in the element (#2539): another element's builder grows,
#       the element's own after the last read, a round left early, a
#       builder behind a list of the element, an implementor added to
#       through its interface, an array of fixed size and views.
#   borrow_accept/for_round_held_parts.iron   the same for an element that
#       holds an interface value (also an optional one, and in a vector)
#       or an enum whose copy makes another value, and for an element that
#       is such an enum (#2326): replaced as a whole, part by part, in a
#       call that was lent the part and in an arm that matched it.
#   borrow_accept/for_array_lent_nocopy_near_misses.iron   what goes on
#       running when a call is lent the variable of a loop over an array
#       whose elements hold a `nocopy` object (#3042; the changes that stop
#       are operand_kept/changed_*, an element that is gone is in
#       operand_kept/kept_lent_array_loop_variable_gone)
#   borrow_accept/for_view_lent_nocopy_near_misses.iron   the same for a loop
#       over a view (#3105; operand_kept/changed_view_*,
#       kept_lent_view_loop_variable_gone)
#   borrow_accept/for_captured_lent_nocopy_near_misses.iron   the same where
#       a lambda or a task lends the captured variable (#3107;
#       operand_kept/changed_captured_*, kept_lent_captured_loop_variable_gone)
#   borrow_accept/for_round_nocopy_parts.iron   the same for an element
#       with a part that is never copied (#2360): a `nocopy` object, also
#       one with a `drop` block, a box beside the part that is replaced,
#       an interface value one of whose implementors holds a box, an enum
#       with a `nocopy` payload.
#   borrow_accept/for_array_copy.iron   the same for a loop over an array
#       of fixed size or a bounded vector (#2136): Strings, a recursive
#       enum, objects, an object with a `drop` block and a handle; the
#       element of the round and of a later round replaced, the vector
#       emptied, the array inside an element of a list that grows.
#   borrow_accept/for_array_pins.iron   the same where the elements own a
#       list, a map or a box or hold a `nocopy` object or a lock (#2136):
#       the loop keeps what every element owns, a string replaced is read
#       as it was, what is behind a list, a table or a lock as it is now,
#       and an element the loop has finished with is replaced whole.
#   borrow_accept/for_array_holds.iron   the same where the elements are
#       or hold an interface value, or an enum whose copy makes another
#       value beside a list (#2136): the loop holds the places of those
#       parts, a value replaced there is read as it was, a large
#       implementor changed where it is as it is now, the list the array
#       lies in grows, and a finished element is removed from the vector.
#   borrow_for_element_stops/*.iron   the same where the element is or owns a
#       list and the variable, a view bound from it or a pointer into it
#       is read after the change, or the element is or owns a box
#       (#2360), or holds a StringBuilder that grows, is finished or is
#       replaced (#2539, with the panic the fixture names in a
#       `-- Panic:` line): accepted in the three modes (in the default
#       mode only where the fixture says so), and stopped by the pin's
#       panic with no invalid read.
#   borrow_for_element_drops/*.iron   the same where the element is, or
#       holds in its own bytes, an object with a `drop` block (#2382): the
#       round guards the element, and the change that would run the block
#       under the round stops the program. Accepted in the three modes (in
#       the unchecked mode only where the fixture says so); stopped with
#       `an element that a for loop is reading was released`, or with the
#       panic the fixture names in a `-- Panic:` line (take(), pop(),
#       remove(); pop() and remove() of a list under a loop over a view),
#       with no invalid read and before any `drop` block runs: the program
#       prints `before` and no line of a `drop` block after it.
#       The fixtures named loop_* are loops over an array of fixed size
#       or a bounded vector (#2398), which read a copy of the array and
#       guard every element they have not finished reading: a later
#       round's element counts as well.
#   borrow_accept/for_loop_guard_near_misses.iron   what such a loop goes
#       on doing: an element whose round is over replaced, the list the
#       array lies in grown, a bounded vector that gains elements.
#   borrow_accept/for_loop_guard_value_parameter.iron   a loop over an
#       array in the bytes of a parameter taken by value (the array, a
#       field, a receiver, the parameter of a function value) takes no
#       guard and builds; an array in a list given by value is guarded
#       in the caller's buffer.
#   borrow_accept/for_round_drop_parts.iron   what such a round goes on
#       doing: another element replaced, the element replaced after the
#       last read of the variable, a part without a `drop` block changed,
#       a round left early.
#   borrow_accept/for_round_ended_part.iron   what the rule for such a part
#       (#2392) leaves accepted.
#   borrow_accept/for_round_parked_*.iron   an enum or an interface
#       value of the element that the round holds by its place (#2326):
#       the value replaced there is parked for the round, whose guard
#       lets it go, and its `drop` block runs after the round's last read,
#       also when an arm or a call inside the round holds the place too.
#       So does a second value given to the place in one round, the
#       whole element when its objects with a `drop` block are all in
#       such parts, and an optional enum.
#   borrow_for_element_gaps/*.iron   what the rule does not follow (a
#       view kept in a `var`, a view bound to a `val` or a slice, an
#       element that holds an interface value or is an enum whose
#       payload has a `drop` block, #2326; an element that holds a
#       StringBuilder changed by a function value read out of a field,
#       #2344, #2539; an element that holds a lock, #2381;
#       view_fixed_function_value_holds_interface, _holds_builder: a view
#       of an array of fixed size behind `self`, #2289, #2539; the first
#       runs clean since the round of a loop over a view keeps an
#       interface value, #2759):
#       accepted with strict. Those named in `kept_gaps` run clean,
#       because the round keeps the element; those named in
#       `guarded_gaps` are stopped by the guard of the round before the
#       `drop` block runs (#2382); those named in `builder_gaps` are
#       stopped by the pin of the builder's buffer (#2539); the others
#       read freed memory. When
#       one comes to be rejected this fails: move the fixture to
#       compile_fail/borrow.
# Usage: borrow_for_element_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_for_element_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

always=0
called=0
called_every=0
kept=0
stopped=0
unkept=0
left=0
guarded=0
builder=0
builder_panic='StringBuilder changed while a for loop is reading the element it is in'
for f in "${TESTS}"/compile_fail/borrow/for_element_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "${out}" | grep -v E0377)" ] ||
            { echo "${out}"; fail "another error (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    case "${name}" in
        for_element_by_*)
            grep -q '^ *//iron:borrow' "${f}" || fail "a change made by a callee needs the hint: ${f}"
            # Without the hint a build without the checker accepts it, or rejects it
            # with E0377 alone: a view of a global that the function a call
            # runs changes is an error of every build (#2840).
            if ! (cd "${work}" && "${IRONC}" check "${name}.iron" > "${name}.log" 2>&1); then
                grep -q 'error\[E0377\]' "${work}/${name}.log" &&
                    [ -z "$(grep -o 'error\[E[0-9]*\]' "${work}/${name}.log" | grep -v E0377)" ] ||
                    { cat "${work}/${name}.log"; fail "rejected without the checker without the hint: ${f}"; }
                called_every=$((called_every + 1))
            fi
            (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
                { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
            called=$((called + 1)) ;;
        *)
            grep -q '^ *//iron:borrow' "${f}" && fail "an error on every build needs no hint: ${f}"
            (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) &&
                fail "builds without the checker: ${f}"
            (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
                { cat "${work}/${name}.log"; fail "does not build with --no-borrow-check: ${f}"; }
            always=$((always + 1)) ;;
    esac
    case "${name}" in
        # A builder that is given another value under the round that reads
        # it has a `drop` block: the guard of the round (#2382). So does a
        # part of numbers with one (#2392).
        for_element_by_ended_part_*|\
        for_element_builder_replaced|for_element_by_builder_replaced|\
        for_element_by_builder_interface_replaced)
            expect=guarded ;;
        # A local array assigned by the body of its own loop: an error of
        # every build, built here with --no-borrow-check, and the store of
        # a local is no reason for the loop to own its copy (#2136).
        # (for_element_by_array_in_unkept_variable, a loop over a part of
        # the variable of a loop over an array whose elements hold an
        # interface value: the outer loop holds the places of those parts
        # and keeps what they own, so the inner loop takes its copy and
        # the fixture runs clean, as for_element_by_array_in_pinned_variable
        # does.)
        # (for_element_by_fixed_view_over_view, #2749, and the loops over a
        # view parameter of #2726 run clean since #2759: the round of a
        # loop over a view keeps an interface value.)
        for_element_fixed_array_replaced)
            expect=fails ;;
        # The list is popped by a function value under a loop over a view of
        # it: the pin of the view stops the program (#2963) before a later
        # round reads the slot that owns nothing (#2772).
        for_element_by_interface_view_param_loop_pop|\
        for_element_by_callee_loop_immediate_lambda)
            expect=left ;;
        # A builder in the element that grows or is finished under the
        # round that reads it: the round has pinned its buffer (#2539).
        for_element_builder*|for_element_by_builder_*|\
        for_element_by_interface_view_slice_inner|\
        for_element_by_function_value_view_fixed_builder)
            expect=builder ;;
        # (for_element_by_bounded_callee: the loop reads the copy it owns,
        # and the second round pops from the vector the first one emptied.)
        for_element_by_method_grows|for_element_by_view_inner_list|for_element_field|\
        for_element_inner_clear|for_element_inner_map|for_element_inner_push|for_element_object|\
        for_element_by_interface_inner_list|for_element_shared_field_inner_list|\
        for_element_by_interface_view_mut_inner_push|for_element_by_interface_view_mut_var_param|\
        for_element_by_view_grows|for_element_by_view_slice_grows|\
        for_element_by_method_relay_receiver_pop|\
        for_element_by_callee_loop_under_view_element_list_pop|\
        for_element_by_callee_loop_under_view_element_method|\
        for_element_by_bounded_callee)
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
                grep -qE 'list changed while a pointer to one of its elements is in use|index out of bounds|bounded vector access out of bounds' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "expected to stop at the pin with no invalid read (exit ${rc}): ${f}"; }
            stopped=$((stopped + 1)) ;;
        guarded)
            [ "${invalid}" -eq 0 ] && [ "${rc}" -eq 134 ] &&
                grep -qE 'an element that a for loop is reading was released|a part of a value that is in use was released' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "expected the guard of the round to stop it with no invalid read (exit ${rc}): ${f}"; }
            guarded=$((guarded + 1)) ;;
        builder)
            [ "${invalid}" -eq 0 ] && [ "${rc}" -eq 134 ] &&
                grep -q "${builder_panic}" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "expected the pin of the builder's buffer to stop it with no invalid read (exit ${rc}): ${f}"; }
            builder=$((builder + 1)) ;;
        fails)
            [ "${invalid}" -eq 1 ] ||
                { cat "${work}/${name}.vg"; fail "listed as not kept, and no invalid read (exit ${rc}): take it off the list: ${f}"; }
            ! grep -qE 'Invalid free|Mismatched free' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "not kept, and what was freed is freed again: ${f}"; }
            unkept=$((unkept + 1)) ;;
        left)
            [ "${invalid}" -eq 0 ] && [ "${rc}" -eq 134 ] &&
                grep -q 'value changed while a view of it is in use' "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "expected the pin of the view to stop it with no invalid read (exit ${rc}): ${f}"; }
            left=$((left + 1)) ;;
    esac
done
[ "${always}" -ge 33 ] || fail "only ${always} fixtures that are errors on every build"
[ "${called}" -ge 133 ] || fail "only ${called} fixtures of a change made by a callee"
[ "${kept}" -ge 100 ] || fail "only ${kept} fixtures whose element the round or the loop keeps"
[ "${stopped}" -eq 17 ] || fail "${stopped} fixtures stopped at the pin, expected 17"
[ "${unkept}" -eq 1 ] || fail "${unkept} fixtures not kept, expected 1"
[ "${left}" -eq 2 ] || fail "${left} fixtures stopped at the pin of a view whose element left, expected 2"
[ "${builder}" -eq 23 ] || fail "${builder} fixtures stopped at the pin of a builder, expected 23"
[ "${guarded}" -eq 6 ] || fail "${guarded} fixtures stopped by the guard of a round, expected 6"

for near in for_element_near_misses for_view_near_misses for_route_near_misses \
            for_route_callee_near_misses for_element_other_name_near_misses for_fixed_callee_loop_near_misses \
            for_optional_array_param_near_misses \
            for_unpinned_near_misses for_view_route_near_misses for_round_keep function_value_field_list \
            for_round_ends_early builder_near_misses builder_lent_near_misses for_round_builder \
            for_round_held_parts for_round_nocopy_parts for_round_locks for_round_lent_parts \
            for_callee_chain_near_misses for_array_copy for_array_pins for_array_holds for_view_holds \
            view_mut_given_near_misses \
            for_fixed_view_near_misses \
            for_round_ended_part for_round_drop_parts for_round_parked_parts for_round_parked_interface_part \
            for_round_parked_under_arm for_round_parked_whole \
            for_view_param_route_near_misses for_view_element_route_near_misses \
            for_loop_guard_near_misses \
            for_loop_guard_value_parameter for_array_lent_nocopy_near_misses \
            for_view_lent_nocopy_near_misses for_captured_lent_nocopy_near_misses; do
    f="${TESTS}/integration/borrow_accept/${near}.iron"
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

# A fixture of the unchecked build whose view is of a part of a global that
# code which is called changes is rejected there with E0377 alone (#2840,
# an error of every build); --no-borrow-check builds it.
every=0
every_build() {
    [ "$3" = "--borrow-check=off" ] && grep -q '^-- Default build only' "$2" && grep -q 'error\[E0377\]' <<< "$1" &&
        [ -z "$(grep -o 'error\[E[0-9]*\]' <<< "$1" | grep -v E0377)" ] ||
        { echo "$1"; fail "rejected (${3:-default}): $2"; }
    every=$((every + 1))
}

stops=0
for f in "${TESTS}"/integration/borrow_for_element_stops/*.iron; do
    [ -e "${f}" ] || continue
    name="stop_$(basename "${f}" .iron)"
    message="$(sed -n 's/^-- Panic: //p' "${f}")"
    [ -n "${message}" ] || message='list changed while a pointer to one of its elements is in use'
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        # A fixture that says so is for the unchecked build: the checker has
        # a rule for it.
        [ "${mode}" != "--borrow-check=off" ] && grep -q '^-- Default build only' "${f}" && continue
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || every_build "${out}" "${f}" "${mode}"
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build --no-borrow-check ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 134 ] && ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
            grep -qF "${message}" "${work}/${name}.vg" ||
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
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        [ "${mode}" != "--borrow-check=off" ] && grep -q '^-- Default build only' "${f}" && continue
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || every_build "${out}" "${f}" "${mode}"
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build --no-borrow-check ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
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
[ "${drops}" -ge 25 ] || fail "only ${drops} fixtures in borrow_for_element_drops"

# The gaps of the checker whose program the round's keep makes run clean.
kept_gaps=" function_value_enum_block_payload function_value_holds_interface function_value_holds_lock view_fixed_function_value_holds_interface view_holds_interface "
# Those the guard of the round stops (#2382).
guarded_gaps=" "
# Those the pin of the builder's buffer stops (#2539).
builder_gaps=" function_value_holds_builder view_fixed_function_value_holds_builder "
gaps_builder=0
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
    elif [[ "${builder_gaps}" == *" ${base} "* ]]; then
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 134 ] && ! grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
            grep -q "${builder_panic}" "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "the pin of the builder's buffer stops this gap, and it did not (exit ${rc}): ${f}"; }
        gaps_builder=$((gaps_builder + 1))
    else
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "a known gap no longer fails at run time: add it to kept_gaps: ${f}"; }
    fi
    gaps=$((gaps + 1))
done

echo "borrow_for_element_memcheck OK (${always} errors on every build, ${called} with the checker (${called_every} of them rejected on every build without the hint); ${kept} kept for the round, ${stopped} stopped at the pin, ${builder} at the pin of a builder, ${guarded} by the guard of a round, ${unkept} not kept; near misses and the kept loops clean, ${stops} stopped by a pin, ${drops} by the guard of a round (${every} of the two rejected on every build), ${gaps} known gaps of which ${gaps_kept} kept, ${gaps_guarded} stopped by the guard and ${gaps_builder} by the pin of a builder)"
