# One object that every turn of a loop sends (#4005) is E0379 with `on` and
# `strict`; a turn that sends another object, or passes on what it received, is
# accepted.
add_test(NAME test_sent_every_turn_matrix
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/sent_every_turn_matrix.py
        $<TARGET_FILE:ironc> --jobs 4)
set_tests_properties(test_sent_every_turn_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "matrix OK")
