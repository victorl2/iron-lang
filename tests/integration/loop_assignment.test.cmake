add_test(NAME test_loop_assignment
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/loop_assignment.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_loop_assignment PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
