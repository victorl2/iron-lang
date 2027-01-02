# A part read out of a value with no name in a turn (#4126): copied when that
# value owns something, moved else. Each is counted on one thread first.
add_test(NAME test_turn_part_copy_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_part_copy_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_part_copy_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_part_copy_matrix OK")
