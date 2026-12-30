# Turns that hand values on, as counts, free places, atomics and channels
# (#3835), held against a model of every order.
add_test(NAME turn_state_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_state_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_state_fuzz 1 60 -j2)
set_tests_properties(turn_state_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_state_fuzz OK")
