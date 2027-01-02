# A helper that starts a task and waits for it before it returns is, for its
# caller, a helper that starts none (#1840): callers by ways of starting, each
# compared with that twin, and the helpers that must go on being refused.
add_test(NAME test_joined_helper_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/joined_helper_matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
set_tests_properties(test_joined_helper_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "joined_helper_matrix OK")
