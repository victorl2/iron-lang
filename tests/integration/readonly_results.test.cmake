add_test(NAME test_readonly_results
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/readonly_results.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_readonly_results PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
