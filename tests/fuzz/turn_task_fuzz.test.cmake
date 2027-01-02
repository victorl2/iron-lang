# Random turns that start tasks under a lock and wait for them later, held against every order
# of their steps (#4284).
add_test(NAME turn_task_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_task_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_task_fuzz 1 400 -j2)
set_tests_properties(turn_task_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_task_fuzz OK")
