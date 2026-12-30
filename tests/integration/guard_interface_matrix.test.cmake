# A handle to an interface value taken from a lock's guard (#3871): what the
# lock holds by what is done with it, each beside the same program with an
# object in the lock.
add_test(NAME test_guard_interface_matrix
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/guard_interface_matrix.py
        $<TARGET_FILE:ironc> --jobs 4)
set_tests_properties(test_guard_interface_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "guard_interface_matrix OK")
