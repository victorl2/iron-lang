# The variable of a loop lent to an operation after the round replaced its
# element (#2517).
add_test(NAME test_lent_after_replace_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/lent_after_replace_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_after_replace_matrix -j 4)
set_tests_properties(test_lent_after_replace_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4)
