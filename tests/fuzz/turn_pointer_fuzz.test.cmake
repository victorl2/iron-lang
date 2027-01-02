# Random turns that read through checked pointers (#4354), held against what
# each of them writes when it runs.
add_test(NAME turn_pointer_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_pointer_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_pointer_fuzz --seed 1 --count 40 --jobs 2)
set_tests_properties(turn_pointer_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_pointer_fuzz OK")
