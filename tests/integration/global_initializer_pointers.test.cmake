# The pointer rules read the initializer of a global as they read the body of
# a function (#2340).
add_test(NAME test_global_initializer_pointers
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/global_initializer_pointers.py
        $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests)
set_tests_properties(test_global_initializer_pointers PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION " 0 wrong")
