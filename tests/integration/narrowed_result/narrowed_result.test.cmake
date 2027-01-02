# The result of a call lent a pointer into a narrowed `var` (#2768): one in
# five programs of the matrix, and every near miss.
add_test(NAME test_narrowed_result_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/narrowed_result_matrix -j 4 --stride 5)
set_tests_properties(test_narrowed_result_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "narrowed_result_matrix OK")
