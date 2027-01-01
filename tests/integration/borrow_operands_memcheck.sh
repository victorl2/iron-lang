#!/usr/bin/env bash
# An operand read in place and changed before its operation uses it (#1522,
# #1534, #1542), or by the function it was lent to (#2007), under valgrind. Two things answer it: the checker rejects
# the program where it runs and sees the change (E0377), and the generated
# code keeps the operand for the operation whatever the mode.
#
#   compile_fail/borrow/operand_*.iron  each is rejected (E0377) in the
#       three modes. Built with the checker off, it no longer reads freed
#       memory: the operand is kept (by the caller, or by the callee when
#       its body may change a place that is not its own) and the program
#       runs, or the pin of the list or map it changes stops it, or the
#       collection whose elements a built-in was ending holds elements
#       again afterwards and the program stops there (#2009: the storage
#       is taken out of the collection before the glue of its elements
#       runs, and an entry leaves a map or a set before its `drop` block
#       runs). The fixtures the keep-alive does
#       not cover are listed in borrow_operands_unkept.txt with the reason,
#       and those must still read freed memory (the list only shrinks).
#   borrow_accept/operand_*.iron        accepted under --borrow-check=strict,
#       prints its expected output and runs without a memory error.
#   borrow_operand_gaps/*.iron          known gaps of the static rule
#       (BORROW-CHECK.md, "Not followed"): accepted under
#       --borrow-check=strict. The keep-alive is not dropped where the
#       checker runs, so each is memory-safe built without the checker and
#       with --borrow-check=strict. When one is rejected the gap is closed:
#       move it to compile_fail/borrow.
#   operand_kept/kept_*.iron            the shapes of the issues, built in
#       the unchecked mode: no memory error and the expected output, which
#       shows the value read before the later operand ran. The
#       kept_interface_* ones (#2023, a held place), the kept_carried_*
#       ones (#2050, a place held or a copy made because of what the callee
#       does) and the kept_lent_* ones (#2027, what a value that is not
#       copied owns) are also checked for leaks, in the default and the
#       release build.
#   operand_kept/stopped_*.iron         a list or a map lent by value is
#       pinned, never copied: the change stops the program with the pin's
#       panic after printing "before", without a memory error.
#       stopped_interface_*.iron (#2032): what an interface value lent
#       by value owns is pinned with the hold of its place; one fixture
#       for each kind of part (a list, a map, a set, a box, the cell of a
#       large variant, and those inside an object, a tuple, an optional,
#       a fixed array, an enum and an interface value it holds).
#       stopped_lent_*.iron (#2027): the same for a value that is not an
#       interface value and is not copied for a call (an object that owns
#       a list, an optional list or map, a set, a fixed array of interface
#       values, the receiver of a `readonly` method, a `for` variable).
#       stopped_lent_*beside_view*.iron (#2426): a value of this kind,
#       or a list, lent beside a writable view of the list it lies in, or
#       beside a lambda that captures the view, is pinned as one read from
#       a global is (kept_lent_beside_view: the callee that frees nothing
#       the value owns runs on).
#       stopped_stage_view_lambda, kept_stage_view_lambda: a list stage
#       whose function captures a writable view of the list.
#       kept_view_later_handle: an element that is a `shared` handle.
#       stopped_interface_list_element_*.iron, stopped_interface_in_element_*.iron
#       (#2033, #2310): an element of a list of interface values, or an
#       interface value in an element of a list, lent by value. The list
#       may grow and other elements may be inserted and removed while
#       the call runs (kept_interface_list_element_list_changes,
#       kept_interface_list_element_queue,
#       kept_interface_in_element_list_changes). Clearing the list and
#       putting a new one in its place stop the program ("one of its
#       elements is lent by value"), and so does removing the element
#       that is lent ("remove() of an element that is in use", "pop()"
#       for pop).
#   operand_kept/handed_out_*.iron      `remove(i)` or `pop()` on a bounded
#       vector hands out the element a call or an arm is reading (#2045):
#       the new owner releases it where no hold looks, so the program
#       stops after printing "before", without a memory error. The
#       elements that only shift keep their holds and the program runs
#       (kept_interface_bounded_moved, match_held/bounded_vector_moved).
#       (An element given by address stops when it shifts, #3000:
#       bounded_moved_sweep.py, the reader `view`.)
#       An arm on the variable of a `for` loop over the vector reads the
#       copy the loop owns (#2136) and runs on (kept_for_remove).
#   operand_kept/released_*.iron        a part of an interface value lent
#       by value that the keep does not keep (#2320: a `nocopy` object or
#       an object with a `drop` block, held by value, in a field, in an
#       object or an array of fixed size the value holds, in an element of
#       a list of interface values, in the variable of a `for` loop) is
#       replaced where the caller keeps the value: the program stops after
#       printing "before", before the `drop` block runs, without a memory
#       error. released_interface_lock_in_object: the part is a lock,
#       which the callee locked after it was destroyed (invalid reads,
#       before). released_*_take: the part is moved out with take(), which
#       stops with its own panic; handed_out_released_pop_part: with pop().
#       released_interface_large_variant_*: the implementor is large and
#       lies behind a pointer; the callee reads a copy of the cell, which
#       is guarded where the variable keeps it (#2891); _nocopy_sibling:
#       also when another implementor of the interface holds an object
#       declared `nocopy` (kept_interface_large_variant_nocopy_sibling:
#       what goes on running, read as it was).
#       released_interface_nocopy_part, released_interface_take: the part
#       is declared `nocopy`, so the program stops earlier, when the
#       method that replaces it or takes it out is entered (#2391, below).
#       kept_interface_nocopy_part, kept_interface_nocopy_part_others:
#       what goes on running (the whole value assigned, another value or
#       element changed, the object the value is a field of replaced).
#   operand_kept/released_lent_*.iron   the same for a value that is not
#       of an interface type (#2390): an object, a tuple, an enum or an
#       optional that holds such a part, or is one, lent by value as an
#       argument, to a function value, to a method reached through an
#       interface, or as the receiver of a method that does not change it.
#       No hold parks such a value, so assigning the whole of it stops
#       the program as well. The bytes the value was read from are
#       guarded for the operation (`$lent_guard`), in a variable, a field,
#       through a handle, in an element of a list (also after the list
#       grew), of a bounded vector, in the variable of a `for` loop.
#       released_lent_get_*: the operand is what `get` or `get_unchecked`
#       lends, also at a computed index and as a receiver (#2580).
#       The places of #2580 (a value behind the handle of its binding,
#       an element of a list laid out in columns, the object behind a
#       handle or a pointer as the receiver, an element of a view, a field
#       behind a pointer a call returns) are in
#       lent_guard_places/released/, run with the matrix there.
#       handed_out_guarded_*: the lent element of a list is taken
#       out with pop() or remove(). released_lent_bounded_shifted: the
#       element was shifted inside a bounded vector first.
#       released_lent_large_variant_replaced: the object holds a large
#       implementor behind a pointer, and the field is assigned: the cell
#       is released where nothing parks it (#2891; the `drop` block ran
#       under the call before).
#       *_lent_type_method: the method is written `Type.method(x)`; its
#       receiver is an operand of the call as that of `x.method()` is
#       (before, nothing was kept for it and a temporary was not dropped).
#       kept_lent_guarded: what goes on running, with the output it had
#       before the guard. operand_kept_cost.iron, *_guard_*: no guard
#       where nothing can release the part.
#   operand_kept/changed_*.iron         an object declared `nocopy`
#       (#2391), held by value in an interface value lent by value, is
#       changed where the caller keeps it by a method of the value (the
#       object itself or a plain part beside it), and no `drop` block
#       need run: the callee reads a copy of the bytes and would read the object as it was
#       (a connection usable after close()). The program stops after
#       printing "before" with `an object that is in use was changed`,
#       without a memory error: the value in a variable, a global given
#       to a `var` parameter, a field, an element of an array of fixed
#       size, an element of a list of interface values (small and large
#       implementor), the variable of a `for` loop, an element given
#       to a method of the same element (#2573), a later argument of
#       the same call that changes the value, a plain part beside
#       the object (an element of an array of fixed size assigned, an
#       element taken out of a bounded vector), a large implementor
#       behind a pointer, which is not copied for the call (#2891).
#       changed_interface_nocopy_var_row, _var_row_owning, _var_concrete,
#       changed_interface_list_var_row (#2585; the other shapes are in
#       var_iface_ref/matrix.py): the value is a `var` parameter that was given a
#       descriptor of its place (an element of a list of interface
#       values by its position, an object of the implementor's type) and
#       is lent on by value from there; the keep recorded the descriptor.
#       kept_interface_var_ref_lent, kept_interface_var_ref_lambda: what
#       goes on running, and a lambda that reads and assigns the captured
#       parameter.
#       kept_interface_nocopy_changed_elsewhere: what goes on running (an
#       implementor without such a part, a change after the call or of
#       another value, the whole value assigned and then changed, the list
#       growing).
#       changed_array_loop_variable, changed_array_in_optional_loop_variable,
#       changed_array_stage_element,
#       changed_bounded_vector_loop_variable_moved,
#       changed_optional_element_loop_variable (#3042): an object that
#       holds one, lent as the variable of a loop over an array of fixed
#       size, by a stage over one, as the variable of a loop over a bounded
#       vector whose elements moved before the call, and as a narrowed
#       variable of a loop over a list of optional elements.
#       changed_array_loop_variable_stored_again,
#       changed_bounded_vector_loop_variable_stored_again,
#       changed_optional_array_loop_variable_stored_again,
#       changed_array_loop_variable_renamed_and_stored_again (#3104): the
#       element, or what its array lies in, was taken out by value and
#       stored again before the call.
#       changed_array_loop_variable_replaced_where_stored_again,
#       changed_array_loop_variable_replaced_in_a_variable,
#       changed_array_loop_variable_replaced_all_zero (#3233): and is
#       replaced there under the call, without memory of its own or after
#       it was changed.
#       changed_array_loop_variable_replaced_in_an_interface_value,
#       changed_array_loop_variable_replaced_behind_its_owner (#3234): and
#       what is replaced under the call only owns the element.
#       kept_lent_array_loop_variable_own_type_replaced: a call lent the
#       object in its own type goes on with the copy of the loop when it is
#       replaced there.
#       changed_loop_variable_nocopy_field, _nocopy_receiver,
#       changed_array_loop_variable_nocopy_itself,
#       changed_loop_variable_nocopy_stored_again,
#       changed_bounded_vector_nocopy_by_callee (#3106): the object itself,
#       out of the variable of a loop, given to a parameter of its own type
#       or the receiver of a method. changed_reversed_list_loop_variable: a
#       list reversed under its loop before the call.
#       kept_loop_variable_nocopy_elsewhere: what goes on running there.
#       changed_view_loop_variable, changed_view_loop_variable_moved,
#       changed_view_of_loop_variable, changed_view_element_of_loop_variable,
#       changed_view_list_cleared (#3105):
#       the same through a view: held in a `val`, given to a function (the
#       element has moved), of an array in the variable of another loop, and
#       of a list that is cleared under the call.
#       changed_captured_* and changed_interface_list_captured_loop_variable
#       (#3107): the same lent from a lambda, a lambda in a lambda or a
#       task that captured the variable: of a loop over a list, an array
#       whose elements moved, a view, a list kept in columns and a list of
#       interface values (also in a round under a method of the element),
#       and of a loop in the lambda over an array in the variable; the object
#       itself (_object) and the receiver of a method (_receiver).
#       changed_nocopy_*view*, changed_view_of_loop_variable_given* (#3688):
#       the object lent out of a view of an array in the variable of a
#       loop, and such a view given to the call.
#       kept_lent_view_of_loop_variable: what goes on running there.
#       changed_columns_element (`xs[0]`), changed_columns_loop_variable and
#       changed_rows_loop_variable_beside_columns: the call in the loop
#       itself, for a list kept in columns and for one in rows of a type
#       another list keeps in columns.
#       kept_interface_nocopy_match_subject: an arm of a type match
#       that changes its subject where it is kept.
#   operand_kept/stopped_lent_beside_receiver.iron,
#   stopped_lent_map_value_beside_receiver.iron, kept_lent_get_argument.iron,
#   kept_lent_columns_element.iron      a value lent beside the place it
#       lies in, which is given by address (#2542): `xs[0].absorb(xs[0])`
#       on a list that is a local, `m.get(k).eat(m.get(k))`, what `get` of
#       a list lends as an argument (the element where the list keeps it),
#       an element of a list laid out in columns. The whole of it is
#       operand_beside_address/matrix.py.
#   operand_kept/changed_interface_list_*.iron   an interface value lent
#       by value that owns a list, a map or a set (#2384). The list is
#       not copied for the call, so a method that writes inside it where
#       the caller keeps the value would leave the callee reading the
#       plain fields as they were and the list as it is now (73 for a
#       value that was 6 and is 173). The method stops before the
#       statement that writes, after "before", with `a value that is in
#       use was changed`, in four builds and without a memory error: an inner
#       list replaced, a number in it assigned, a number added to it, a
#       String in a list replaced, a map written; by the callee, a
#       function value, a later argument, a `var` parameter; the value
#       in a global, a local, a field of an element, an element of a
#       list (small and large implementor), the variable of a `for`
#       loop; the list in an object the implementor holds by value.
#       kept_interface_list_contents: what goes on running, each callee
#       reading the value as it was at the call (a method that replaces
#       a number, a String, an enum, a part of an object held by value,
#       an element of an array of fixed size and writes in no list; a
#       method that does not change its receiver; a change before or
#       after the call or of another value; the whole value assigned),
#       and the two rows that are not interface values.
#       tests/integration/lent_list_changed/matrix.py holds the whole
#       table (test_lent_list_changed_matrix).
#   operand_kept_cost.iron              where nothing can free the operand
#       the generated C has no retain and no pin (functions quiet_*), and
#       where something can it has one (functions kept_*).
#       A handle every caller holds is not counted (#3526, quiet_held_*).
#   operand_kept/kept_lent_by_holder.iron   the calls where some caller
#       does not hold what it lends (#3526): a field, a variable given by
#       address beside itself, a global, an element, an object replaced
#       whole, a function used as a value, a method of an interface.
#   operand_kept/kept_carried_for_variable.iron   the operand is the
#       variable of a `for` loop, or a part of it, and the callee replaces
#       the element it copied (#2136): the keep is taken on the element.
#   operand_kept/stopped_address_*.iron, kept_address_operands.iron   an
#       operand given by address (a `var` argument, the receiver of a
#       method that changes it or of a built-in method, an argument lent to
#       a parameter that takes no copy, #2008): each list the address goes
#       into is pinned while the later operands run, each handle it goes
#       through is retained for the call. An element given to a `*T`
#       parameter is held the same way (#2791, pointer_operand_held/
#       matrix.py). stopped_address_pointer_callee_*.iron,
#       stopped_address_lent_callee_call.iron,
#       kept_address_pointer_operands.iron (#2767): the change is made
#       by the expression that gives the function called (the result of
#       a call or of a method, an element of a list of functions), which
#       is evaluated after the arguments; what goes on running.
#   operand_kept/stopped_parts_*.iron, kept_parts_values.iron   an operand
#       that may not be copied implicitly because it owns a list, a map or
#       a set or holds an interface value (an object, an optional, a set;
#       also as the receiver of a method that is given the value, #2165):
#       what it owns is kept while the later operands run, counted parts
#       by a retain and buffers by a pin. kept_parts_* is checked for
#       leaks in the default and the release build.
#   operand_kept/stopped_stage_*.iron, kept_stage_elements.iron   the
#       element a list stage (`forEach`, `map`, `filter`, `reduce`) hands
#       to its function, which replaces it where it is (#2266): the stage
#       is lowered as the loop it stands for, so the element is kept for
#       the call by its kind. kept_stage_* is checked for leaks in the
#       default and the release build. kept_stage_operands.iron: the
#       list a `filter` goes over and a list given to `reduce` as the
#       start value are read once, and stay whole.
#       kept_stage_nocopy_implementor.iron,
#       kept_stage_nocopy_implementor_array.iron (#2623, #2670): an element
#       that holds an interface value one of whose declared implementors
#       holds a part that is never copied has no keep as an operand; the
#       round of the loop the stage is lowered to keeps it by what it
#       owns, and over a fixed array the loop holds the place of the
#       interface value in every element it has still to read.
#       borrow_accept/operand_stage_nocopy_implementor.iron is the
#       program of the issue, which the checker accepts in every mode.
#       kept_stage_array_nocopy_parts.iron,
#       kept_stage_array_of_interface.iron (#2670),
#       stopped_stage_array_interface_beside_box.iron (#2623): a fixed
#       array or a bounded vector whose elements hold a lock, a channel
#       or a `nocopy` object, are such interface values, or hold one
#       beside a `Box` of their own: the stage is the loop over the
#       array, which keeps each element until its round is over.
#       kept_stage_reduce_handle.iron (#2623): the accumulator of a
#       `reduce` takes a count of a handle it is started with from a
#       binding.
#   operand_kept/kept_lent_box_*.iron, stopped_lent_box_*.iron   a value
#       that owns a Box, which a parameter borrows through a pointer
#       (#2319): where the variable may be written while the operation
#       runs, the callee is given the address of the bytes the value had
#       when the operand was evaluated (an argument, the receiver of a
#       method that does not change it), and the cell of the Box is
#       pinned.
#       kept_lent_box_receiver_routes.iron, kept_lent_box_receiver_behind_handle.iron,
#       kept_box_receiver_arena_binding.iron,
#       kept_lent_box_receiver_handle_replaced_by_callee.iron,
#       stopped_lent_box_behind_handle_replaced.iron,
#       stopped_lent_box_behind_pointer_replaced.iron (#2419): the same
#       for a receiver that is the object behind a `shared` handle or a
#       pointer, a `heap` or an arena binding (as an argument too), or
#       the first argument of `T.m(x)`: each kind of value that owns a
#       Box by each way of reaching the receiver.
#       kept_lent_box_type_method_temporary.iron (#2870): `T.m(make())`
#       drops its temporary after the call.
#       kept_lent_type_method_changing_temporary.iron (#2617): the same
#       for a method that changes its receiver.
#       kept_value_receiver_behind_handle.iron,
#       kept_lent_value_receiver_handle_replaced_by_callee.iron,
#       stopped_lent_value_receiver_behind_handle.iron, _behind_pointer.iron,
#       _later_argument.iron (#2864): a receiver that owns no Box, given
#       by value to a method that does not change it, behind a `shared`
#       handle, a pointer or a `heap` binding. The object is read where
#       the receiver is written and what it owns is pinned; the handle
#       it was read through is kept while the method runs. (The shapes
#       by kind, route and change: receiver_behind_handle/matrix.py.)
#   operand_kept/kept_lent_box_beside_nocopy.iron,
#   kept_lent_guarded_copy_ways.iron, changed_lent_nocopy_part_*.iron,
#   released_lent_copy_lock_replaced.iron   a value that holds, in its own
#       bytes, a lock, an object declared `nocopy`, an object with a `drop`
#       block or an interface value, and that a parameter borrows through
#       a pointer (#2420): it is lent as the bytes it had at the call,
#       under the guard of the bytes it was read from. kept_*: a plain
#       field changed under the call is read as it was, by kind and by the
#       way the value reaches the parameter, and what goes on running
#       beside the stops. changed_*: the object declared `nocopy` in it is
#       changed where the caller keeps it, by a method, by an assignment
#       to a field or an element, through a `var` parameter, by a method
#       of a part, by a list in it that grows; the value as an argument,
#       a receiver, an element of a list and the variable of a `for` loop.
#       released_*: the value is replaced under the call and its lock
#       would be destroyed. operand_kept_cost.iron,
#       kept_stage_array_lock_summing: the keep stays where the function
#       writes a global, and is taken out where it writes nothing.
#   operand_kept/*_lent_nocopy_implementor*.iron   a value that holds an
#       interface value one of whose implementors is or holds a `nocopy`
#       object, and no such part in its own bytes (#2431, #2576): it is
#       given as its bytes and nothing kept what it owns, so the callee
#       read freed memory. stopped_*: an object replaced under the call
#       stops at the pin of its list or of the cell of a large
#       implementor, like an object whose interface has no such
#       implementor. changed_*: a method that changes the `nocopy` object
#       where the caller keeps it stops the program (#2391). released_*:
#       a part with a `drop` block is not released under the call (as
#       before). kept_lent_nocopy_implementor: an enum is held by its
#       place and the replaced value parked, an object whose `nocopy`
#       object has no `drop` block is read from kept memory, and the near
#       misses run.
# Usage: borrow_operands_memcheck.sh IRONC_BIN TESTS_DIR [GROUP]
# GROUP: one of `rejected` (the rejected and accepted fixtures and the
# known gaps), `kept`, `stopped` (with handed_out and released) and
# `changed` (with the cost); without it all of them. Each is a ctest of its
# own: together they came within a tenth of the time limit of one.
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
GROUP="${3:-all}"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_operands_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
case "${GROUP}" in all|rejected|kept|stopped|changed) ;; *) fail "no group '${GROUP}'" ;; esac
in_group() { [ "${GROUP}" = all ] || [ "${GROUP}" = "$1" ]; }
PIN_MESSAGE='list changed while a pointer to one of its elements is in use'
UNKEPT="${TESTS}/integration/borrow_operands_unkept.txt"

# run NAME: valgrind on ${work}/NAME.bin; sets rc.
run() {
    valgrind -q --error-exitcode=77 "${work}/$1.bin" > "${work}/$1.out" 2> "${work}/$1.vg"
    rc=$?
}
# Neither an invalid access nor anything else valgrind reports.
no_memory_error() {
    ! grep -qE '^==[0-9]+== ' "${work}/$1.vg"
}
# The fixtures whose change is made by a method that writes inside a list,
# a map or a set of an interface value lent by value: the method is
# stopped before the statement that writes, before the pin is asked (#2384).
LENT_LIST_MESSAGE='^iron: a value that is in use was changed'
LENT_LIST_CHANGED='stopped_interface_inner_list_replaced stopped_interface_large_variant_list_grows \
    stopped_interface_list_element_large_part_grows stopped_interface_list_element_part_grows \
    stopped_interface_list_grows stopped_interface_list_of_interface_values \
    stopped_interface_map_grows \
    stopped_interface_object_list stopped_interface_set_grows \
    stopped_interface_vector_of_lists'
LENT_LIST_REJECTED='operand_interface_changed_in_place operand_ended_part_in_list'
stopped_by_pin() {
    [ "${rc}" -eq 134 ] && no_memory_error "$1" || return 1
    # stopped_lent_written_*.iron (#2876): the change is a statement that
    # writes into an element of a list, or into the cell of a `Box`, that
    # the running call reads through its copy of the value that owns it.
    case "$1" in stopped_lent_written_*)
        grep -q "${LENT_LIST_MESSAGE}" "${work}/$1.vg"
        return ;;
    esac
    case " ${LENT_LIST_CHANGED} " in
    *" $1 "*) grep -q "${LENT_LIST_MESSAGE}" "${work}/$1.vg" ;;
    *) grep -q "${PIN_MESSAGE}" "${work}/$1.vg" ;;
    esac
}
# The stop of a list one of whose elements is lent by value (#2310): the
# list may grow, so the text is not the one of a pointer into it.
LENT_MESSAGE='^iron: list changed while one of its elements is lent by value'
# The stop of a part with a `drop` block that would be released where a
# lent value lies (#2320, #2390), and the rejected fixtures that end so
# with the checker off.
GUARD_MESSAGE='^iron: a part of a value that is in use was released'
GUARDED='operand_callee_drop_block operand_ended_part_callee operand_ended_part_beside_string operand_ended_part_relay operand_ended_part_val operand_ended_part_moved operand_ended_part_after_push'
# The stop of a collection that holds elements again when an operation
# that ended its elements is over (#2009): the `drop` block of an element
# put them there. The rejected fixtures that end so with the checker off.
CHANGED_MESSAGE='^iron: collection changed while its elements were ending'
CHANGED='operand_clear_runs_drop'
# The stop of an interface value that is replaced while a call uses a part
# of it (#2849, #3447; narrowed_pin_memcheck.sh has the forms of it).
NARROWED_MESSAGE='an interface value was replaced while a call that uses its implementor is running'
NARROWED='operand_part_of_interface_given_function'
stopped_by_message() {
    [ "${rc}" -eq 134 ] && grep -q "$2" "${work}/$1.vg" && no_memory_error "$1"
}

accepted=0
gaps=0
shapes=0
stopped=0
quiet=0
costly=0
rejected=0
kept=0
pinned=0
guarded=0
changed_stops=0
narrowed_stops=0
lent_list_stops=0
unkept=0
if in_group rejected; then
for f in "${TESTS}"/compile_fail/borrow/operand_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
    done
    # Without the hint the checker is off for the program, and it builds.
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    run "${name}"
    if grep -q "^${name} " "${UNKEPT}"; then
        { [ "${rc}" -eq 77 ] && grep -qE 'Invalid (read|write)' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "listed in borrow_operands_unkept.txt and no longer reads freed memory (exit ${rc}), take it off the list: ${f}"; }
        unkept=$((unkept + 1))
    elif stopped_by_pin "${name}"; then
        pinned=$((pinned + 1))
    elif stopped_by_message "${name}" "${GUARD_MESSAGE}"; then
        # A part with a `drop` block would be released under the reader
        # (#2390): only the fixtures named here may stop that way.
        case " ${GUARDED} " in *" ${name} "*) ;; *)
            cat "${work}/${name}.vg"; fail "stopped by the guard of a lent value, and not expected to: ${f}" ;;
        esac
        guarded=$((guarded + 1))
    elif stopped_by_message "${name}" "${LENT_LIST_MESSAGE}"; then
        # A method writes inside a list of an interface value that a call
        # still reads by value (#2384): only the fixtures named here.
        case " ${LENT_LIST_REJECTED} " in *" ${name} "*) ;; *)
            cat "${work}/${name}.vg"; fail "stopped where a lent value is changed, and not expected to: ${f}" ;;
        esac
        lent_list_stops=$((lent_list_stops + 1))
    elif stopped_by_message "${name}" "${CHANGED_MESSAGE}"; then
        case " ${CHANGED} " in *" ${name} "*) ;; *)
            cat "${work}/${name}.vg"; fail "stopped where a collection is changed by its own elements, and not expected to: ${f}" ;;
        esac
        changed_stops=$((changed_stops + 1))
    elif stopped_by_message "${name}" "${NARROWED_MESSAGE}"; then
        case " ${NARROWED} " in *" ${name} "*) ;; *)
            cat "${work}/${name}.vg"; fail "stopped where an interface value is replaced, and not expected to: ${f}" ;;
        esac
        narrowed_stops=$((narrowed_stops + 1))
    else
        { [ "${rc}" -eq 0 ] && no_memory_error "${name}"; } ||
            { cat "${work}/${name}.vg"; fail "memory error or failure with the checker off (exit ${rc}): ${f}"; }
        kept=$((kept + 1))
    fi
    rejected=$((rejected + 1))
done
[ "${rejected}" -ge 30 ] || fail "only ${rejected} rejected fixtures found"
[ "${narrowed_stops}" -eq "$(wc -w <<< "${NARROWED}")" ] ||
    fail "${narrowed_stops} fixtures stopped where an interface value is replaced, expected: ${NARROWED}"
[ "${guarded}" -eq "$(wc -w <<< "${GUARDED}")" ] ||
    fail "${guarded} fixtures stopped by the guard of a lent value, expected: ${GUARDED}"
[ "${lent_list_stops}" -eq "$(wc -w <<< "${LENT_LIST_REJECTED}")" ] ||
    fail "${lent_list_stops} fixtures stopped where a lent value is changed, expected: ${LENT_LIST_REJECTED}"
[ "${changed_stops}" -eq "$(wc -w <<< "${CHANGED}")" ] ||
    fail "${changed_stops} fixtures stopped where a collection is changed by its own elements, expected: ${CHANGED}"
listed="$(grep -c '^operand_' "${UNKEPT}")"
[ "${listed}" -eq "${unkept}" ] || fail "borrow_operands_unkept.txt lists ${listed} fixtures, ${unkept} of them exist"

accepted=0
for f in "${TESTS}"/integration/borrow_accept/operand_*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" || { echo "${out}"; fail "rejected: ${f}"; }
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    run "${name}"
    [ "${rc}" -eq 0 ] || { cat "${work}/${name}.vg"; fail "memory error or failure at run time (exit ${rc}): ${f}"; }
    cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
        { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs: ${f}"; }
    accepted=$((accepted + 1))
done
[ "${accepted}" -gt 0 ] || fail "no accepted fixtures found"

gaps=0
for f in "${TESTS}"/integration/borrow_operand_gaps/*.iron; do
    [ -e "${f}" ] || continue
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" ||
        { echo "${out}"; fail "a known gap is closed, move the fixture to compile_fail/borrow: ${f}"; }
    for mode in "--borrow-check=off" "--borrow-check=strict"; do
        name="gap_$(basename "${f}" .iron)_${mode##*=}"
        (cd "${work}" && "${IRONC}" build "${f}" ${mode} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${mode:-default}): ${f}"; }
        run "${name}"
        stopped_by_pin "${name}" || { [ "${rc}" -eq 0 ] && no_memory_error "${name}"; } ||
            { cat "${work}/${name}.vg"; fail "a program the rule misses is not memory-safe (${mode:-default}, exit ${rc}): ${f}"; }
    done
    gaps=$((gaps + 1))
done
fi

if in_group kept; then
shapes=0
for f in "${TESTS}"/integration/operand_kept/kept_*.iron; do
    name="$(basename "${f}" .iron)"
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    run "${name}"
    { [ "${rc}" -eq 0 ] && no_memory_error "${name}"; } ||
        { cat "${work}/${name}.vg"; fail "memory error or failure at run time (exit ${rc}): ${f}"; }
    cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
        { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs: ${f}"; }
    # A held place parks what is released there and releases it when the
    # operation ends (#2023), a copy made for the callee's sake is
    # dropped then (#2050), and what a lent value owns is let go then
    # (#2027, #2165): nothing is lost, in the release build either.
    case "${name}" in kept_interface_*|kept_carried_*|kept_address_*|kept_lent_*|kept_parts_*|kept_stage_*)
        for flag in "" "--release"; do
            (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
                { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
            valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "memory error or leak (${flag:-default}): ${f}"; }
            cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
                { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs (${flag:-default}): ${f}"; }
        done ;;
    esac
    shapes=$((shapes + 1))
done
[ "${shapes}" -ge 17 ] || fail "only ${shapes} kept fixtures found"
fi

if in_group stopped; then
stopped=0
lent_stops=0
for f in "${TESTS}"/integration/operand_kept/stopped_*.iron; do
    name="$(basename "${f}" .iron)"
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    run "${name}"
    case "${name}" in
    stopped_interface_list_element_popped|stopped_interface_list_element_removed|stopped_interface_in_element_removed)
        op=remove
        case "${name}" in *_popped) op=pop ;; esac
        stopped_by_message "${name}" "^iron: ${op}() of an element that is in use" ||
            { cat "${work}/${name}.vg"; fail "not stopped where the lent element is handed out (exit ${rc}): ${f}"; }
        lent_stops=$((lent_stops + 1)) ;;
    stopped_interface_list_element_cleared|stopped_interface_list_element_list_replaced|stopped_interface_in_element_cleared|stopped_interface_in_element_list_replaced)
        stopped_by_message "${name}" "${LENT_MESSAGE}" ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin of a lent element (exit ${rc}): ${f}"; }
        lent_stops=$((lent_stops + 1)) ;;
    *)
        stopped_by_pin "${name}" || { cat "${work}/${name}.vg"; fail "not stopped by the pin (exit ${rc}): ${f}"; } ;;
    esac
    [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
        { cat "${work}/${name}.out"; fail "stopped somewhere else: ${f}"; }
    stopped=$((stopped + 1))
done
[ "${stopped}" -ge 38 ] || fail "only ${stopped} stopped fixtures found"
[ "${lent_stops}" -eq 7 ] || fail "${lent_stops} stops of a lent element found, 7 expected"
handed=0
for f in "${TESTS}"/integration/operand_kept/handed_out_*.iron; do
    name="$(basename "${f}" .iron)"
    op=remove
    case "${name}" in *_pop*) op=pop ;; esac
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    run "${name}"
    { [ "${rc}" -eq 134 ] && grep -q "^iron: ${op}() of an element that is in use" "${work}/${name}.vg" &&
        no_memory_error "${name}"; } ||
        { cat "${work}/${name}.vg"; fail "not stopped where the element is handed out (exit ${rc}): ${f}"; }
    [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
        { cat "${work}/${name}.out"; fail "stopped somewhere else: ${f}"; }
    handed=$((handed + 1))
done
[ "${handed}" -ge 4 ] || fail "only ${handed} handed-out fixtures found"
released=0
for f in "${TESTS}"/integration/operand_kept/released_*.iron; do
    name="$(basename "${f}" .iron)"
    message='a part of a value that is in use was released'
    # A nocopy object is stopped earlier, when the method that changes the
    # value it is in is entered (#2391).
    case "${name}" in
    released_interface_nocopy_part|released_interface_take) message='an object that is in use was changed' ;;
    # So is one in an interface value an object holds, since the object
    # is given as its bytes and its implementors are recorded (#2431).
    released_lent_interface_in_object) message='an object that is in use was changed' ;;
    # The assignment of the enum changes the object first, and releases the
    # value it replaced last (#2805).
    released_lent_enum_payload) message='an object that is in use was changed' ;;
    *_take*) message='take() of a value that is in use' ;;
    esac
    for flag in "" "--release"; do
        (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
        run "${name}"
        { [ "${rc}" -eq 134 ] && grep -q "^iron: ${message}" "${work}/${name}.vg" &&
            no_memory_error "${name}"; } ||
            { cat "${work}/${name}.vg"; fail "not stopped where the part is released (${flag:-default}, exit ${rc}): ${f}"; }
        # The last line: no `drop` block ran between "before" and the stop.
        [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
            { cat "${work}/${name}.out"; fail "stopped somewhere else (${flag:-default}): ${f}"; }
    done
    released=$((released + 1))
done
[ "${released}" -ge 10 ] || fail "only ${released} released fixtures found"
fi

if in_group changed; then
changed=0
for f in "${TESTS}"/integration/operand_kept/changed_*.iron; do
    name="$(basename "${f}" .iron)"
    for flag in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
        run "${name}"
        case "${name}" in
        changed_interface_list_*) message="${LENT_LIST_MESSAGE}" ;;
        changed_view_list_cleared|changed_view_list_cleared_kept_in_columns_elsewhere) message='^iron: list changed while one of its elements is lent by value' ;;
        *) message='^iron: an object that is in use was changed' ;;
        esac
        { [ "${rc}" -eq 134 ] && grep -q "${message}" "${work}/${name}.vg" &&
            no_memory_error "${name}"; } ||
            { cat "${work}/${name}.vg"; fail "not stopped where the object is changed (${flag:-default}, exit ${rc}): ${f}"; }
        # The last line: the callee read nothing after the change.
        [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
            { cat "${work}/${name}.out"; fail "stopped somewhere else (${flag:-default}): ${f}"; }
    done
    changed=$((changed + 1))
done
[ "${changed}" -ge 92 ] || fail "only ${changed} changed fixtures found"

# The cost: a retain or a pin only where something can free the operand.
cost="${TESTS}/integration/operand_kept_cost.iron"
(cd "${work}" && cp "${cost}" cost.iron && "${IRONC}" build cost.iron --emit-c > cost.log 2>&1) ||
    { cat "${work}/cost.log"; fail "does not build: ${cost}"; }
body() {   # the C function Iron_$1 of the program
    awk -v f="Iron_$1" '$0 ~ ("^[A-Za-z_][A-Za-z0-9_ *]* " f "\\(.*\\) \\{$") { on = 1 } on { print } on && /^}/ { exit }' \
        "${work}/.iron-build/cost.c"
}
KEEPS='iron_string_retain|iron_rc_retain|iron_closure_retain|iron_list_iter_pin|iron_list_row_hold|iron_list_grow_pin|_pin\(&|iron_match_hold|_copied\(&|iron_lent_guard'
PLACE_KEEPS='iron_list_iter_pin|iron_list_row_hold|iron_list_grow_pin|_pin\(&|iron_match_hold|iron_lent_guard'
FOR_KEEPS='iron_match_hold|_copied\(&'
# A list stage (#2266) has the pin of its list, as before, and the pin of
# the loop it is lowered to: what the `stage` fixtures measure is the keep
# of the element for each call (a retain, the walk of what it owns, a
# hold of its place or a copy).
STAGE_KEEPS='iron_string_retain|iron_closure_retain|\(\*_lent\)|iron_match_hold|_copied\(&'
quiet=0
for fn in $(grep -oE '^func quiet_[a-z0-9_]+' "${cost}" | cut -d' ' -f2); do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    # A function that calls a method through an interface, or is given a
    # function value, holds its own parameters (#2007): what the interface
    # fixtures measure is the hold of the interface value at the call.
    case "${fn}" in
        quiet_interface_*) pat="${PLACE_KEEPS}" ;;
        # A loop over a list another name can reach has the loop's own
        # pin where the body calls a function that may free: what the
        # `for` fixtures measure is the keep of the loop variable (#2136).
        quiet_for_*) pat="${FOR_KEEPS}" ;;
        quiet_stage_*) pat="${STAGE_KEEPS}" ;;
        # The guard of the bytes a lent value lies in, not the count of the
        # handle they are read through (#3478).
        quiet_guard_*) pat='iron_lent_guard' ;;
        # The count of a handle the function was lent, and the one of a call
        # through a handle in a field (#3497).
        quiet_param_*) pat='iron_rc_retain' ;;
        quiet_pin_*) pat='_rcpin' ;;
        quiet_view_*) pat='iron_view_pin' ;;
        *) pat="${KEEPS}" ;;
    esac
    if grep -qE "${pat}" <<< "${b}"; then echo "${b}"; fail "${fn} keeps an operand that nothing can free"; fi
    quiet=$((quiet + 1))
done
costly=0
for fn in $(grep -oE '^func kept_[a-z0-9_]+' "${cost}" | cut -d' ' -f2); do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    pat="${KEEPS}"
    case "${fn}" in
        kept_stage_*) pat="${STAGE_KEEPS}" ;;
        kept_guard_*) pat='iron_lent_guard' ;;
        kept_param_*) pat='iron_rc_retain' ;;
        kept_pin_*) pat='_rcpin' ;;
        kept_view_*) pat='iron_view_pin' ;;
        # The pin of the list itself (#2881).
        kept_nested_*) pat='iron_list_iter_pin|_hold_pin' ;;
    esac
    grep -qE "${pat}" <<< "${b}" || { echo "${b}"; fail "${fn} does not keep its operand"; }
    costly=$((costly + 1))
done
{ [ "${quiet}" -ge 76 ] && [ "${costly}" -ge 80 ]; } || fail "cost fixture: ${quiet} quiet and ${costly} kept functions found"
# An operation on an atomic number is over with its one access (#3497).
for fn in atomicint_get atomicint_add atomicint_compare_and_set atomicbool_get atomicbool_set; do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    if grep -qE 'iron_rc_retain|_copied\(&' <<< "${b}"; then echo "${b}"; fail "${fn} counts the handle of its cell"; fi
done
# The guard of a lock in a `val` field of an object that stays counts neither
# the lock nor the handle it gives out, any other counts both (#3526).
b="$(body locker_quiet_lock)"
{ grep -q '_lent_lock(' <<< "${b}" && grep -q '_lent_get(' <<< "${b}" && grep -q '_lent_unlock(' <<< "${b}"; } ||
    { echo "${b}"; fail "quiet_lock counts a lock or a handle that stays"; }
b="$(body locker_kept_lock)"
[ -n "${b}" ] || fail "no C function for kept_lock"
if grep -q '_lent_' <<< "${b}"; then echo "${b}"; fail "kept_lock does not count what can be replaced"; fi

# shared_change.c takes the natives of json and time to run no function
# value of the program: none of them is given one or keeps one.
for src in iron_json.c iron_time.c; do
    [ -f "${TESTS}/../src/stdlib/${src}" ] || fail "src/stdlib/${src} not found"
    if grep -q 'Iron_Closure' "${TESTS}/../src/stdlib/${src}"; then
        fail "src/stdlib/${src} handles a function value: take its natives off the list in shared_change.c (runtime_reads_values)"
    fi
done
fi

echo "borrow_operands_memcheck OK (${GROUP}: ${rejected} rejected; with the checker off ${kept} run clean, ${pinned} are stopped by a pin, ${unkept} listed as not kept read freed memory; ${accepted} accepted ran clean; ${gaps} known gaps memory-safe in both modes; ${shapes} kept and ${stopped} stopped shapes; ${quiet} quiet and ${costly} kept call sites)"
