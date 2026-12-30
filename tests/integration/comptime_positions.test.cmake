add_test(NAME test_comptime_positions
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/comptime_positions.py $<TARGET_FILE:ironc>)
set_tests_properties(test_comptime_positions PROPERTIES LABELS "integration")
