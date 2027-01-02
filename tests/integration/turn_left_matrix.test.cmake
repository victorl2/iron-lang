# Waits that count, tasks past their lock, Floats, two clocks, and a loop run again (#4284).
add_test(NAME test_turn_left_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_left_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_left_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_left_matrix OK")
