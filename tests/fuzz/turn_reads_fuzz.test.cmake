# Random turns of which one writes a page in a `copy` or a `drop` block and another one only
# reads it, with and without a lock (#4251).
add_test(NAME turn_reads_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_reads_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_reads_fuzz 1 1500 -j2)
set_tests_properties(turn_reads_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_reads_fuzz OK")
