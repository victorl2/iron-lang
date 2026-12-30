# Random functions that make, lend, move and drop values with a `drop` block
# (#3879), held against what each of them does when it runs.
add_test(NAME turn_end_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_end_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_end_fuzz 1 24 -j2)
set_tests_properties(turn_end_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_end_fuzz OK")
