# An object that a function, a block or a function given by name sends (#3969):
# used afterwards beside the receiver it is E0379 with `on` and `strict`; the
# correct twins are accepted.
add_test(NAME test_sent_by_callee_matrix
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/sent_by_callee_matrix.py
        $<TARGET_FILE:ironc> --jobs 4)
set_tests_properties(test_sent_by_callee_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "matrix OK")
