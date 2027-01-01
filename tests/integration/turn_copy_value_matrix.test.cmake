# A `copy` block of a list, an optional, an enum or an element runs where the
# value is known to have it: two turns that copy one race, and turns that copy
# their own, or one after the other, do not (#4044).
add_test(NAME test_turn_copy_value_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_copy_value_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_copy_value_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_copy_value_matrix OK")
