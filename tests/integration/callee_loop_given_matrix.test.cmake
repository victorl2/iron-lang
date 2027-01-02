# A function given to a callee, against the `for` loop the callee runs it in,
# when the list lies behind a handle or the function changes its own parameter
# (#2130, #1774, #2688).
add_test(NAME test_callee_loop_given_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/callee_loop_given_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_callee_loop_given_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "callee_loop_given_matrix OK")
