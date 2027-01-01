# Turns chosen by functions of the library or by something that is not told (#4263): what the
# compiler calculates, held against the program that runs.
add_test(NAME test_turn_library_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_library_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_library_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_library_matrix OK")
