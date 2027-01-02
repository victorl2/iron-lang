# A `copy` or `drop` block that no turn of a parallel `for` runs hides nothing
# of what the turns do with a function value (#4353).
add_test(NAME test_turn_unused_block_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_unused_block_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_unused_block_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_unused_block_matrix OK")
