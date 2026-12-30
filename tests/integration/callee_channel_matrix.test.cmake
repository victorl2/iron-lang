# An object that goes through a channel which callees send and receive on
# (#3962), or that a callee sends (#3969), and a lock that is filled after it
# was sent. The race is E0379 with `on` and `strict`; the correct twins are
# accepted.
add_test(NAME test_callee_channel_matrix
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/callee_channel_matrix.py
        $<TARGET_FILE:ironc> --jobs 4)
set_tests_properties(test_callee_channel_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "matrix OK")
