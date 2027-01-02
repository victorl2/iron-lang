# A function value against the `for` loop it is run in, when no name at the
# loop or at the call says which function it is (#2582).
add_test(NAME test_callee_loop_value_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/callee_loop_value_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_callee_loop_value_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "callee_loop_value_matrix OK")
