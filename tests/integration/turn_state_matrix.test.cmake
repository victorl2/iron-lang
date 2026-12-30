# What a turn writes is up to a value that another turn may change: in a
# lock, an atomic, a channel, a global or behind an interface (#3835).
add_test(NAME test_turn_state_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_state_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_state_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_state_matrix OK")
