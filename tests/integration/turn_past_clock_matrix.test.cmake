# A block that writes for some values only, run by the turns of a parallel `for`
# after a call of the clock or by two ways to one entry of a map (#4155).
add_test(NAME test_turn_past_clock_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_past_clock_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_past_clock_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_past_clock_matrix OK")
