# Where a `for` round lets go of its element (#2976, #4241, #2627): after the
# last read of its variable on every way through the round, for every loop
# that keeps one. Two of the eight loop kinds here run for every element, the
# others for every 5th.
if(Python3_FOUND)
    foreach(_part "list-;1" "fixed-;1" "-;5")
        list(GET _part 0 _only)
        list(GET _part 1 _stride)
        string(REPLACE "-" "" _name "${_only}")
        if(_name STREQUAL "")
            set(_name "others")
        endif()
        add_test(NAME test_for_round_end_matrix_${_name}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/round_end_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_end_matrix_${_name} -j 2
                --only=${_only} --stride=${_stride})
        set_tests_properties(test_for_round_end_matrix_${_name} PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 2 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "for_round_end_matrix OK")
    endforeach()
endif()
