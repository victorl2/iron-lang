# One turn of a parallel loop writes a page in a block and another one only reads it, long
# loops before the write, and handles of tasks in fields and lists (#4251).
add_test(NAME test_turn_reads_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_reads_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_reads_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_reads_matrix OK")
