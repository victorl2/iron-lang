# What a turn of a parallel for only reads, in a method, a lambda or a copy (#4263).
add_test(NAME test_turn_only_reads_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_only_reads_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_only_reads_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_only_reads_matrix OK")
