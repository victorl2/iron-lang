# Waits that give up, tasks between their start and their end, and second calls (#4306).
add_test(NAME test_turn_between_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_between_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_between_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 3
    PASS_REGULAR_EXPRESSION "turn_between_matrix OK")
