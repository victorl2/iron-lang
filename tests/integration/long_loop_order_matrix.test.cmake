# Long loops of `main` whose result depends on the order in which things are
# asked for and end, over maps, arrays of a fixed length, enums, values with
# drop and copy blocks and functions in fields (#4030).
add_test(NAME test_long_loop_order_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/long_loop_order_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_long_loop_order_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "long_loop_matrix OK")
