# The element of a `for` loop changed through an interface under another name,
# or under the inner loop of a nest (#2856): what the loop is over by what is
# changed by who makes the change, checked in the three modes and run without
# the checker. One program in seven here; the whole matrix (matrix.py without
# --stride) when the rule for the variable of a loop changes.
add_test(NAME test_loop_other_name_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/loop_other_name_matrix -j 4 --stride 7)
set_tests_properties(test_loop_other_name_matrix PROPERTIES
    LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 600
    PASS_REGULAR_EXPRESSION "loop_other_name_matrix OK")
