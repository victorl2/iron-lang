# A `copy` block that writes a global writes it where the copy is made, so a
# lock taken later, or let go before, does not order it (#3811). What copies is
# counted by running each spelling.
add_test(NAME test_turn_copy_block_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_copy_block_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_copy_block_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_copy_block_matrix OK")
