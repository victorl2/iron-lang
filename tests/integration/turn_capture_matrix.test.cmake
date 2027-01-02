# What ends with a closure or a task, for everything it captured (#4362).
add_test(NAME test_turn_capture_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_capture_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_capture_matrix -j2)
set_tests_properties(test_turn_capture_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_capture_matrix OK")
