add_test(NAME test_weak_type
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/weak_type.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_weak_type PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
