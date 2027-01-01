# How often the `copy` blocks of a turn run, and on what (#4049): the pass
# follows a turn past its copies, so it must count them as the program does.
add_test(NAME test_turn_copy_order_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_copy_order_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_copy_order_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_copy_order_matrix OK")
