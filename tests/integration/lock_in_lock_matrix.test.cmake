# A lock around values that have locks of their own (#4340).
add_test(NAME test_lock_in_lock_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/lock_in_lock_matrix.py $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_lock_in_lock_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "lock_in_lock_matrix OK")
