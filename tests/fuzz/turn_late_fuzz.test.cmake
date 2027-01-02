# Random long loops in turns, and tasks before a parallel loop, against a model that runs
# every round and every order of the steps (#4223).
add_test(NAME turn_late_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_late_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_late_fuzz 1 1200 -j2)
set_tests_properties(turn_late_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_late_fuzz OK")

# The same with functions that are called with more than one number, and lists of handles.
add_test(NAME turn_late_more_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_late_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_late_more_fuzz 1 1200 -j2 --more)
set_tests_properties(turn_late_more_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_late_fuzz OK")

# Up to three tasks that wait for each other and are interrupted, and other spellings of
# the long loop (#4233).
add_test(NAME turn_late_orders_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_late_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_late_orders_fuzz 1 600 -j2 --orders)
set_tests_properties(turn_late_orders_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_late_fuzz OK")
