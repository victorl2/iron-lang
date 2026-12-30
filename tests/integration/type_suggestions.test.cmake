add_test(NAME test_type_suggestions
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/type_suggestions.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_type_suggestions PROPERTIES LABELS "integration;diagnostics" TIMEOUT 120)
