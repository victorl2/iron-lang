# A long loop of `main` that makes objects, lists, tuples, maps or views, or
# lends values, before turns that do what it came to (#4012).
add_test(NAME test_long_loop_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/long_loop_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_long_loop_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "long_loop_matrix OK")
