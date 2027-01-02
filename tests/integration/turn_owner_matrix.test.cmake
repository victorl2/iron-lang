# When the tasks that main started before a parallel for are waited for (#4263): who has the
# handle, and which pool or group the task is in.
add_test(NAME test_turn_owner_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_owner_matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_turn_owner_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_owner_matrix OK")
