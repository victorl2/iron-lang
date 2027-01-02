# Turns that depend on what others change in an atomic or under a lock, late turns,
# and globals that a declaration changes (#4203).
add_test(NAME test_turn_shared_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_shared_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_shared_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_shared_matrix OK")
