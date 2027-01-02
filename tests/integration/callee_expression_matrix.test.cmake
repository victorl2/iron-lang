# A callee that is an expression is evaluated after the arguments (#2807):
# what it changes and what it reads, beside the same call with that work
# written as an argument, in every mode and under valgrind.
foreach(part RANGE 0 5)
    add_test(NAME test_callee_expression_matrix_${part}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/callee_expression_matrix.py
                $<TARGET_FILE:ironc> --jobs 4 --part ${part}/6)
    set_tests_properties(test_callee_expression_matrix_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4)
endforeach()
