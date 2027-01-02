add_test(NAME test_task_pointer_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/task_pointer_matrix.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_task_pointer_matrix PROPERTIES LABELS "integration;codegen" TIMEOUT 600 PROCESSORS 4)
