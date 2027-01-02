# Orders of tasks before a parallel loop, late rounds that a changing value leads to, and
# loops in which a lock or an atomic keeps the turns apart (#4233).
add_test(NAME test_turn_orders_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_orders_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_turn_orders_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_orders_matrix OK")
