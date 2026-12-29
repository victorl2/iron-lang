# Negative corpus: each fixture MUST fail `ironc check` and stderr MUST
# contain the sibling .expected substring (full message text, richer than the
# bare-code assertions in v4-fail). Runs through the same run_tests.sh
# negative handler as v4-fail. Shell-script based tests cannot run on Windows.
if(NOT WIN32)
    add_test(
        NAME test_compile_fail
        COMMAND ${CMAKE_SOURCE_DIR}/tests/run_tests.sh
                compile_fail
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_compile_fail PROPERTIES
        LABELS "integration;compile-fail" PROCESSORS 2)
    # E0388: one diagnostic on each marked line of the void_* fixtures and
    # nothing else.
    add_test(
        NAME test_void_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/void_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_void_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A function cannot keep a nocopy argument (#2299): the marked error
    # on each marked line of the keep_nocopy_shapes* fixtures and nothing
    # else, in every mode.
    add_test(
        NAME test_keep_nocopy_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_keep_nocopy_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A global is an owner like a local (#3832): naming one nocopy value in
    # the initializer of another global is the marked error on each marked
    # line of global_nocopy_shapes.iron and nothing else, in every mode.
    add_test(
        NAME test_global_nocopy_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc global_nocopy_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_global_nocopy_positions PROPERTIES
        LABELS "integration;compile-fail")
    # `set_unchecked` stores in a list as `set` does (#2782): the marked
    # error on each marked line of list_store_shapes.iron and nothing
    # else, in every mode.
    add_test(
        NAME test_list_store_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc list_store_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_list_store_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A JsonStream ends by finish() on every way out and its result is
    # used, and what a reader lends ends with its next step (#3332): the
    # marked error on each marked line and nothing else, in every mode.
    foreach(shapes json_stream_shapes json_lent_shapes)
        add_test(
            NAME test_${shapes}
            COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                    ${CMAKE_BINARY_DIR}/ironc ${shapes}
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_${shapes} PROPERTIES
            LABELS "integration;compile-fail")
    endforeach()
    # A place declared `T` given to a `var` parameter of type `T?`
    # (#2491): E0217 on each marked line of var_param_optional_place.iron
    # and nothing else, in every mode.
    add_test(
        NAME test_var_param_optional_place
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc var_param_optional_place
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_var_param_optional_place PROPERTIES
        LABELS "integration;compile-fail")
    # `self` as a whole in an `init` before every field is assigned (#3241):
    # the marked error on each marked line of the init_partial_self*
    # fixtures and nothing else, in every mode.
    add_test(
        NAME test_init_partial_self_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc init_partial_self
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_init_partial_self_positions PROPERTIES
        LABELS "integration;compile-fail")
    # `rows.get(i)` on a list of lists is the element `rows[i]` (#1982):
    # the marked error on each marked line of list_get_shapes.iron and
    # nothing else, in every mode.
    add_test(
        NAME test_list_get_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc list_get_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_list_get_positions PROPERTIES
        LABELS "integration;compile-fail")
    # `Box[T](v)`, `Mutex[T](v)` and `RWLock[T](v)` keep their value as
    # `Box(v)` does (#2869), in a generic object's instance too: the
    # marked error on each marked line of the box_store_shapes* fixtures
    # and nothing else, in every mode.
    add_test(
        NAME test_box_store_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc box_store_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_box_store_positions PROPERTIES
        LABELS "integration;compile-fail")
    # `return x` of a binding the function does not own, whose value is,
    # holds or keeps a nocopy part (#2784): one error on each marked line
    # of return_lent_nocopy.iron and nothing else, in every mode.
    add_test(
        NAME test_return_lent_nocopy_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc return_lent_nocopy
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_return_lent_nocopy_positions PROPERTIES
        LABELS "integration;compile-fail")
    # The setter of a `pub var` field is not given a value that cannot be
    # copied (#2880): the marked error on each marked line of
    # pub_setter_nocopy_shapes.iron and nothing else, in every mode.
    add_test(
        NAME test_pub_setter_nocopy_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc pub_setter_nocopy_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_pub_setter_nocopy_positions PROPERTIES
        LABELS "integration;compile-fail")
    # `heap v` and `shared v` of a value read from a place copy it
    # (#2934): a nocopy part, also one held through a list, a map, an enum
    # payload, an optional or a tuple, is E0286, and `heap xs` of a list is
    # E0328: the marked error on each marked line of heap_copy_shapes.iron
    # and nothing else, in every mode.
    add_test(
        NAME test_heap_copy_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc heap_copy_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_heap_copy_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A view is not kept as the payload of an enum (#2615): the marked
    # error on each marked line of the view_enum_shapes* fixtures and
    # nothing else, in every mode.
    add_test(
        NAME test_view_enum_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/view_enum_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_view_enum_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A view under `heap`, and a list or a Box of views that only a call makes
    # (#2641): the marked error on each marked line of
    # view_made_shapes.iron and nothing else, in every mode.
    add_test(
        NAME test_view_made_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc view_made_shapes
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_view_made_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A lambda is held to the view rules of a signature and of a function
    # body (#2640): the marked error on each marked line of the
    # view_lambda_shapes* fixtures and nothing else, in every mode.
    add_test(
        NAME test_view_lambda_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/view_lambda_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_view_lambda_positions PROPERTIES
        LABELS "integration;compile-fail")
    # What a spawn body returns (#1545): the marked error on each marked
    # line of the spawn_return_* fixtures and nothing else.
    add_test(
        NAME test_spawn_return_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/spawn_return_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_spawn_return_positions PROPERTIES
        LABELS "integration;compile-fail")
    # E0389: one diagnostic on each marked line of the assign_target_*
    # fixtures (an assignment target that is not a place, #1814).
    add_test(
        NAME test_assign_target_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/assign_target_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_assign_target_positions PROPERTIES
        LABELS "integration;compile-fail")
    # E0202: an unknown name in an impl list or a bound, once, at the name.
    add_test(
        NAME test_interface_name_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/interface_name_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_interface_name_positions PROPERTIES
        LABELS "integration;compile-fail")
    # E0202: == and != on an enum with no equality, once at each (#1682).
    add_test(
        NAME test_enum_eq_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/enum_eq_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_enum_eq_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A match arm of the wrong kind (E0202, #1550) or an integer arm that is
    # not a constant (E0349, #1602), once, at the arm.
    add_test(
        NAME test_match_arm_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/match_arm_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_match_arm_positions PROPERTIES
        LABELS "integration;compile-fail")
    # E0395: a function with a `var` parameter used as a value and a lambda
    # with a `var` parameter, once for each, in every mode; calls by name
    # stay accepted (#1541).
    add_test(
        NAME test_var_param_value_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/var_param_value_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_var_param_value_positions PROPERTIES
        LABELS "integration;compile-fail")
    # E0243 and E0242: what a pure method may not write, its `var`
    # parameters and, through the functions it calls, globals; in every
    # mode, with the reads next to each write accepted (#1987).
    add_test(
        NAME test_pure_write_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/pure_write_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_pure_write_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A `threadsafe func` place given to a `var` parameter of a plain function
    # type (#3401), the same way.
    add_test(
        NAME test_var_param_function_place
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc var_param_function_place
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_var_param_function_place PROPERTIES
        LABELS "integration;compile-fail")
    # E0208 for the other elements of a list whose own element the turns of
    # a parallel `for` write, when the list is the value of a map: every way
    # to hold the list by every write and every use, in every mode, with
    # what stays accepted (#2575).
    add_test(
        NAME test_parallel_turn_map_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/compile_fail/turn_map_matrix.py
                ${CMAKE_BINARY_DIR}/ironc
    )
    set_tests_properties(test_parallel_turn_map_matrix PROPERTIES
        LABELS "integration;compile-fail"
        PASS_REGULAR_EXPRESSION "turn map matrix: .* 0 wrong" TIMEOUT 300)
    # Every other pair of types that differ (#3401), the same way.
    add_test(
        NAME test_var_param_other_places
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/keep_nocopy_positions.sh
                ${CMAKE_BINARY_DIR}/ironc var_param_other_places
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_var_param_other_places PROPERTIES
        LABELS "integration;compile-fail")
    # E0208: an outer binding given to a `var` parameter in a parallel
    # `for`, and a mutating call on one in any expression position, in
    # every mode; the same on a local and on the iteration's own element
    # stays accepted, and so does the loop without `parallel` (#2016).
    add_test(
        NAME test_parallel_write_positions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/parallel_write_positions.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_parallel_write_positions PROPERTIES
        LABELS "integration;compile-fail")
    # A name declared at the end of the body changes no error of the
    # loop: generated programs and the fixtures, as they are and with the
    # names of the outer bindings declared again there (#2306).
    add_test(
        NAME test_parallel_same_name
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/fuzz/parallel_same_name.py
                ${CMAKE_BINARY_DIR}/ironc ${CMAKE_BINARY_DIR}/parallel_same_name 1 100 -j2
    )
    set_tests_properties(test_parallel_same_name PROPERTIES
        LABELS "integration;compile-fail;borrow" PROCESSORS 2)
    # The closures a turn runs, by what they change and how the turn comes
    # to them, beside the same closures that only read (#3790).
    add_test(
        NAME test_parallel_closure_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/fuzz/parallel_closure_matrix.py
                ${CMAKE_BINARY_DIR}/ironc -j2
    )
    set_tests_properties(test_parallel_closure_matrix PROPERTIES
        LABELS "integration;compile-fail;borrow" PROCESSORS 2
        PASS_REGULAR_EXPRESSION "parallel_closure_matrix OK")
    # E0379 for the turns of a parallel `for` in every build: the
    # parallel_for_* fixtures with their marker taken out are rejected in
    # the default mode too, and accepted there without `parallel` (#2216).
    add_test(
        NAME test_parallel_turns_every_build
        COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/parallel_turns_every_build.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_parallel_turns_every_build PROPERTIES
        LABELS "integration;compile-fail"
        PASS_REGULAR_EXPRESSION "parallel_turns_every_build OK")
    # A parallel `for` whose turns call a function held in a field (#2437):
    # the ways a turn reaches the function by what the function does, E0380
    # in every mode, and the programs beside the rule, which a build without
    # the borrow checker accepts.
    add_test(
        NAME test_field_call_turn_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/field_call_turn_matrix.py
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_field_call_turn_matrix PROPERTIES
        LABELS "integration;compile-fail;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "field_call_turn_matrix OK")
endif()
