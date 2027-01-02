# A callee lends a place while it runs its function parameter, whatever way
# the parameter came to the call (#2148).
add_test(NAME test_lent_param_origin_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_param_origin_matrix)
set_tests_properties(test_lent_param_origin_matrix PROPERTIES
    LABELS "codegen;borrow" TIMEOUT 600
    PASS_REGULAR_EXPRESSION "lent_param_origin_matrix OK")
