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
            TIMEOUT 900
            PASS_REGULAR_EXPRESSION "stage_keep_matrix (OK|SKIPPED)")
    endforeach()
endif()
