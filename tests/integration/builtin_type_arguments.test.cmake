add_test(NAME test_builtin_type_arguments
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/builtin_type_arguments.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_builtin_type_arguments PROPERTIES LABELS "integration" TIMEOUT 120)
