# A `copy` or a `drop` block that writes through a handle of a value which the
# turns of a parallel `for` copy from outside the loop: a race in every build,
# also where no global names the object (#4129).
add_test(NAME test_turn_outer_handle_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_outer_handle_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_outer_handle_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_outer_handle_matrix OK")
