# A turn takes the object of a global out of a channel, and another one reads
# the global (#4029).
add_test(NAME test_turn_object_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_object_matrix.py
        ${CMAKE_BINARY_DIR} -j 2)
set_tests_properties(test_turn_object_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_object_matrix OK")
