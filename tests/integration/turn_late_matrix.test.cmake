# Writes in a late round of a long loop, tasks that start late, and `Time.unix_ms()` (#4223).
add_test(NAME test_turn_late_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_late_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_late_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_late_matrix OK")
