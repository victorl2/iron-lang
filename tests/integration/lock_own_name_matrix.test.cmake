# An object that a function puts in a lock and then uses by its own name
# (#3866), beside a thread that takes the lock: the ways it gets there, what
# names it, how the function is called. The race is E0379 with `on` and
# `strict`; a name used before the object is put there, or while the guard is
# held, is accepted.
add_test(NAME test_lock_own_name_matrix
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/lock_own_name_matrix.py
        $<TARGET_FILE:ironc> --jobs 4)
set_tests_properties(test_lock_own_name_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "matrix OK")
