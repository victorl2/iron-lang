# Turns that ask about an element of their own, or about a number calculated
# before the loop, and then copy one value for all of them (#4173).
add_test(NAME test_turn_own_question_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/turn_own_question_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_own_question_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_own_question_matrix OK")
