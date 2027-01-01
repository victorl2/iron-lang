# A `copy` or `drop` block of a value that is not there (`null`, an empty
# list) is not run on the same object by every turn (#3702).
add_test(NAME test_turn_empty_block_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_empty_block_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_empty_block_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 120 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_empty_block_matrix OK")
