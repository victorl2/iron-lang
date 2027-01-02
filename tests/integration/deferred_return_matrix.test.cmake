# A returned pointer against the `defer` blocks and the drops that run before
# the caller reads it, by every way a function returns one (#2340).
add_test(NAME test_deferred_return_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/deferred_return_matrix.py
        $<TARGET_FILE:ironc>)
set_tests_properties(test_deferred_return_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION " 0 wrong")
