# What long loops in the turns of a parallel for come to, and what other turns find in the
# middle of them (#4263): closures, defer, Floats, atomics and locks.
add_test(NAME test_turn_late_values_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_late_values_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_late_values_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_late_values_matrix OK")
