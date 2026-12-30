# Where values end (#3879): the order in which `drop` blocks run, held against
# what the program does.
add_test(NAME test_turn_end_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_end_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_end_matrix -j2)
set_tests_properties(test_turn_end_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_end_matrix OK")
