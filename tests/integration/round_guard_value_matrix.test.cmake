# The guard of a `for` round goes by what is in the element (#2659).
if(NOT WIN32)
    add_test(NAME test_round_guard_value_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/round_guard_value_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/round_guard_value_matrix --scripts 12)
    set_tests_properties(test_round_guard_value_matrix PROPERTIES
        LABELS "integration" TIMEOUT 900 PROCESSORS 4)
endif()
