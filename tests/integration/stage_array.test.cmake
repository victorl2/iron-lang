# A list stage over a fixed array or a bounded vector while its function
# replaces elements (#2670): the programs of stage_keep/matrix.py whose
# stage goes over an array, one in eleven of each.
if(UNIX AND Python3_EXECUTABLE)
    foreach(stage_array_place fixed bounded)
        add_test(NAME test_stage_array_${stage_array_place}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stage_keep/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/stage_array_${stage_array_place}
                -j 2 --only -lambda-${stage_array_place}- --stride 11)
        set_tests_properties(test_stage_array_${stage_array_place} PROPERTIES
            LABELS "integration"
            PROCESSORS 2
            TIMEOUT 900
            PASS_REGULAR_EXPRESSION "stage_keep_matrix (OK|SKIPPED)")
    endforeach()
    # The same where the array is a part of a value an enclosing round, call
    # or arm keeps: one program in nine, for the loop and for each stage.
    add_test(NAME test_stage_array_own_copy
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stage_keep/own_copy_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/stage_array_own_copy -j 2 --stride 9)
    set_tests_properties(test_stage_array_own_copy PROPERTIES
        LABELS "integration"
        PROCESSORS 2
        TIMEOUT 900
        PASS_REGULAR_EXPRESSION "own_copy_matrix (OK|SKIPPED)")
    # Random programs with a stage over an array, each beside the same
    # program with a `for` loop in its place (--seed and --count for more).
    add_test(NAME test_stage_array_loop_twin
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stage_keep/loop_twin.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/stage_array_loop_twin -j 2 --count 30)
    set_tests_properties(test_stage_array_loop_twin PROPERTIES
        LABELS "integration"
        PROCESSORS 2
        TIMEOUT 900
        PASS_REGULAR_EXPRESSION "stage_loop_twin (OK|SKIPPED)")
endif()
