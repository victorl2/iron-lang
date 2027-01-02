# Random turns that ask different things about one number (#4164): which of them
# race is found by trying every number.
add_test(NAME turn_answers_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_answers_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_answers_fuzz 1 1000 -j2)
set_tests_properties(turn_answers_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_answers_fuzz OK")
# The same with elements of their own and numbers calculated before the loop (#4173).
add_test(NAME turn_answers_wide_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_answers_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_answers_wide_fuzz 1 800 --wide -j2)
set_tests_properties(turn_answers_wide_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_answers_fuzz OK")
# The same with numbers that changed before the loop, and lists that were filled there (#4187).
add_test(NAME turn_answers_before_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_answers_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_answers_before_fuzz 1 500 --before -j2)
set_tests_properties(turn_answers_before_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_answers_fuzz OK")
