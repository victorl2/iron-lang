# A part of the element with a `drop` block, replaced under the loop that
# reads it: the checker refuses what the run stops and nothing else (#2392).
# Every 11th of the programs.
if(Python3_FOUND)
    add_test(NAME test_for_round_ended_part_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/ended_part_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_ended_part_matrix -j 2 --stride 11)
    set_tests_properties(test_for_round_ended_part_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 2 TIMEOUT 600
        PASS_REGULAR_EXPRESSION "for_round_ended_part_matrix OK")
endif()
