# Turns of a parallel for that wait for each other in a loop of their own, and one too few (#4263).
add_test(NAME test_turn_barrier_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_barrier_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_barrier_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_barrier_matrix OK")
