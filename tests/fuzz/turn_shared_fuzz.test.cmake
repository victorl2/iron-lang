# Random turns that ask what other turns change (#4203): which of them race is found
# by following every order of their steps.
add_test(NAME turn_shared_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_shared_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_shared_fuzz 1 600 -j2)
set_tests_properties(turn_shared_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_shared_fuzz OK")
