# A `for` loop over a list behind a checked pointer, against what changes the
# list under the name of the object it lies in (#2341).
add_test(NAME test_pointer_loop_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/pointer_loop_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_pointer_loop_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "pointer_loop_matrix OK")
