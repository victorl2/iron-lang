# The turns of a parallel `for` run a callee that is an expression after the arguments (#4336).
add_test(NAME test_turn_callee_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_callee_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_callee_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "turn_callee_matrix OK")
