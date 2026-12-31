# How often a value is copied that a `return` or a new object gives (#4115).
add_test(NAME test_turn_copy_owner_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_copy_owner_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_copy_owner_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_copy_owner_matrix OK")
