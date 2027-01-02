# Random functions that make closures, hand them on and let go of them (#4362),
# held against what each of them does when it runs.
add_test(NAME turn_capture_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_capture_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_capture_fuzz 1 16 -j2)
set_tests_properties(turn_capture_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_capture_fuzz OK")
